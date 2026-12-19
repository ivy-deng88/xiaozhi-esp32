#include "dual_eye_display.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <sdkconfig.h>

#include <cstdio>
#include <cstring>

#define TAG "DualEye"

namespace {

// GC9A01 expects the high byte of each RGB565 pixel first; the compositor
// stores byte-swapped pixels directly (swap_bytes=true at render calls),
// and the half-res upscale writes swapped bytes while expanding.

// Nearest-neighbour 2x upscale from the half-res scratch buffer into the
// full framebuffer, byte-swapping on store (GC9A01 wire order).
void Upscale2x(const uint16_t* src, uint16_t* dst, int dst_w, int src_w) {
    for (int y = 0; y < dst_w; ++y) {
        const uint16_t* srow = src + (size_t)(y >> 1) * src_w;
        uint16_t* drow = dst + (size_t)y * dst_w;
        for (int x = 0; x < dst_w; ++x) {
            const uint16_t px = srow[x >> 1];
            drow[x] = (uint16_t)((px >> 8) | (px << 8));
        }
    }
}

// The per-pixel renderer plus one panel's SPI transfer costs ~50 ms. With
// subtitles off the OLED is event-driven, so 60 ms is a reasonable compromise:
// ~16 fps eyes while still leaving CPU1 time for LVGL status updates.
constexpr int kFrameIntervalMs = 60;

// Frame-period knobs for strategies A/B/C (compositor has kSnapPoseCut et
// al.): A uses these periods with 1-frame pose cuts; B (render speedup)
// lowers mirror/dual periods toward 60ms and restores morphs; C keeps
// periods and stretches envelopes. Animated frames step per path:
// mirror frames cost ~86ms of work, dual frames ~134ms, so 110ms / 150ms
// periods hold with margin and vTaskDelay(remainder) absorbs work
// variance - every Tick lands exactly one period after the previous one.
// This mirrors the pre-Larva delivery discipline (backup 6da555f: ~35ms
// of work inside a 60ms period, hence perfectly uniform sampling). A
// single 170ms period for everything (tried first) made attack/fade
// morphs only 3-4 frames long and read as steppy/stuttering arrivals;
// per-path periods plus longer attack envelopes (compositor) give
// transitions 6-9 samples. Static/standby loop iterations (fingerprint
// skip) keep the fast 60ms cadence for blink responsiveness.
constexpr int kMirrorFrameMs = 110;
constexpr int kDualFrameMs = 150;
constexpr int kStaticLoopMs = 60;
// Blink frames step faster (100ms): a blink is a ~400ms event and at
// 170ms steps it read as slow/stuttery. Standby blinks take the mirror
// path (~95ms work) so 100ms holds; blinks during dual-path expressions
// overrun slightly and land at their ~140ms work cadence instead, which
// the accumulated blink clock absorbs as a snappier snap.
constexpr int kBlinkFrameMs = 100;
constexpr int kCachedBlinkFrameMs = 60;

// (Diagnostic A/B concluded 2026-12-13: angry - which never takes the
// mirror path - flips the same way, so the mirror path was exonerated;
// the cause was animation frequencies/envelope timing vs frame cadence,
// fixed in the compositor. Mirror fast path restored.)

// The LCD SPI driver reads this buffer directly from PSRAM. Match its DMA
// alignment so it never has to allocate and copy a second frame buffer.
constexpr size_t kFrameBufferAlignment = 64;
// Diagnostic comparison: replace the entire image on each visible change.
// Restore partial refresh only after checking for persistent stale pixels.
constexpr bool kPartialRefresh = false;
constexpr int kTransferTimeoutMs = 250;

}  // namespace

DualEyeDisplay::DualEyeDisplay(esp_lcd_panel_handle_t left, esp_lcd_panel_handle_t right, int width,
                               int height, esp_lcd_panel_io_handle_t left_io,
                               esp_lcd_panel_io_handle_t right_io)
    : compositor_(width, height) {
    width_ = width;
    height_ = height;
    panels_[0] = left;
    panels_[1] = right;
    panel_ios_[0] = left_io;
    panel_ios_[1] = right_io;

    for (int eye = 0; eye < 2; ++eye) {
        if (panels_[eye] == nullptr) continue;
        if (panel_ios_[eye] == nullptr) {
            ESP_LOGE(TAG, "Missing panel IO for eye %d", eye);
            return;
        }
        transfer_done_[eye] = xSemaphoreCreateBinary();
        if (transfer_done_[eye] == nullptr) {
            ESP_LOGE(TAG, "Failed to allocate DMA completion semaphore for eye %d", eye);
            return;
        }
        esp_lcd_panel_io_callbacks_t callbacks = {};
        callbacks.on_color_trans_done = OnTransferDone;
        ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(
            panel_ios_[eye], &callbacks, transfer_done_[eye]));
    }

    lock_ = xSemaphoreCreateRecursiveMutex();
    // The renderer is the sole owner of EyeCompositor. Public setters enqueue
    // small commands instead of mutating animation state from application,
    // protocol, or MCP tasks while a frame is being rendered.
    command_queue_ = xQueueCreate(12, sizeof(Command));
    if (command_queue_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create eye command queue");
        return;
    }

    const size_t fb_size = (size_t)width * height * sizeof(uint16_t);
    for (int eye = 0; eye < 2; ++eye) {
        for (int i = 0; i < 2; ++i) {
            framebuffers_[eye][i] = static_cast<uint16_t*>(heap_caps_aligned_alloc(
                kFrameBufferAlignment, fb_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (framebuffers_[eye][i] == nullptr) {
                // Fall back to internal RAM rather than going blind.
                framebuffers_[eye][i] = static_cast<uint16_t*>(
                    heap_caps_aligned_alloc(kFrameBufferAlignment, fb_size, MALLOC_CAP_8BIT));
            }
            if (framebuffers_[eye][i] == nullptr) {
                ESP_LOGE(TAG, "Failed to allocate eye %d framebuffer %d (%u bytes)", eye, i,
                         (unsigned)fb_size);
                return;
            }
            memset(framebuffers_[eye][i], 0, fb_size);
            ESP_LOGI(TAG, "buffer eye=%d slot=%d addr=%p bytes=%u", eye, i,
                     static_cast<void*>(framebuffers_[eye][i]), (unsigned)fb_size);
        }
    }

    // Half-resolution scratch buffers (conversation modes; see RenderFrame).
    {
        const size_t half_size = (size_t)(width_ / 2) * (height_ / 2) * sizeof(uint16_t);
        for (int eye = 0; eye < 2; ++eye) {
            half_fbs_[eye] = static_cast<uint16_t*>(
                heap_caps_aligned_alloc(kFrameBufferAlignment, half_size,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (half_fbs_[eye] == nullptr) {
                half_fbs_[eye] = static_cast<uint16_t*>(
                    heap_caps_aligned_alloc(kFrameBufferAlignment, half_size, MALLOC_CAP_8BIT));
            }
            if (half_fbs_[eye] == nullptr) {
                ESP_LOGW(TAG, "No half-res buffer for eye %d; conversation mode stays full-res", eye);
            }
        }
    }

    // CPU1, priority 1 while idle (same as LVGL, below
    // the whole audio chain: opus/afe 3, output 4, input 8). Experiments
    // since: prio3 timesliced with audio (eye stretch + TTS warble),
    // prio2 better for audio but eyes still stretched by unpinned audio
    // tasks landing on CPU1, CPU0@prio2 starved protocol/downlink (TTS
    // delayed seconds, 406ms spikes). The backup coexisted because its
    // per-frame work was ~35ms and content steps were tiny. Blink frames get
    // a short priority-2 boost below; audio tasks remain higher priority.
    ESP_LOGI(TAG, "refresh=%s dma_wait=on timeout=%dms size=%dx%d stride=%uB "
                  "blink_prio=2 raster=O3 submit=both blink_trace=deferred",
             kPartialRefresh ? "partial" : "full", kTransferTimeoutMs, width_, height_,
             (unsigned)(width_ * sizeof(uint16_t)));
    BaseType_t ok =
        xTaskCreatePinnedToCore(RenderTaskEntry, "eye_render", 6144, this, 1, &task_, 1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to start eye render task");
        task_ = nullptr;
    }
}

DualEyeDisplay::~DualEyeDisplay() {
    if (task_ != nullptr) {
        vTaskDelete(task_);
        task_ = nullptr;
    }
    for (int eye = 0; eye < 2; ++eye) {
        if (transfer_done_[eye] == nullptr) continue;
        // Never release a source buffer or callback context still in use by DMA.
        if (transfer_pending_[eye]) {
            xSemaphoreTake(transfer_done_[eye], portMAX_DELAY);
        }
        esp_lcd_panel_io_callbacks_t callbacks = {};
        ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(panel_ios_[eye], &callbacks,
                                                                nullptr));
        vSemaphoreDelete(transfer_done_[eye]);
    }
    for (auto& eye_fbs : framebuffers_) {
        for (auto& fb : eye_fbs) {
            if (fb != nullptr) {
                heap_caps_free(fb);
                fb = nullptr;
            }
        }
    }
    for (auto& fb : half_fbs_) {
        if (fb != nullptr) {
            heap_caps_free(fb);
            fb = nullptr;
        }
    }
    if (blink_cache_ != nullptr) {
        heap_caps_free(blink_cache_);
    }
    if (lock_ != nullptr) {
        vSemaphoreDelete(lock_);
        lock_ = nullptr;
    }
    if (command_queue_ != nullptr) {
        vQueueDelete(command_queue_);
        command_queue_ = nullptr;
    }
}

bool DualEyeDisplay::Lock(int timeout_ms) {
    if (lock_ == nullptr) {
        return false;
    }
    TickType_t ticks = (timeout_ms <= 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(lock_, ticks) == pdTRUE;
}

void DualEyeDisplay::Unlock() {
    if (lock_ != nullptr) {
        xSemaphoreGiveRecursive(lock_);
    }
}

bool DualEyeDisplay::SetEmotion(const char* emotion) {
    return SetEmotion(emotion, 0, -1.0f);
}

bool DualEyeDisplay::SetEmotion(const char* emotion, int duration_ms) {
    return SetEmotion(emotion, duration_ms, -1.0f);
}

bool DualEyeDisplay::SetEmotion(const char* emotion, int duration_ms, float intensity) {
    if (emotion == nullptr || command_queue_ == nullptr) {
        return false;
    }
    Command command{};
    command.type = CommandType::kEmotion;
    command.duration_ms = duration_ms;
    command.intensity = intensity;
    snprintf(command.emotion, sizeof(command.emotion), "%s", emotion);
    return xQueueSend(command_queue_, &command, 0) == pdTRUE;
}

void DualEyeDisplay::SetGazeAngle(float degrees) {
    if (command_queue_ == nullptr) return;
    Command command{};
    command.type = CommandType::kGaze;
    command.value = degrees;
    xQueueSend(command_queue_, &command, 0);
}

void DualEyeDisplay::SetMode(EyeMode mode) {
    if (command_queue_ == nullptr) return;
    Command command{};
    command.type = CommandType::kMode;
    command.mode = mode;
    xQueueSend(command_queue_, &command, 0);
}

void DualEyeDisplay::SetFrozen(bool frozen) {
    if (command_queue_ == nullptr) return;
    Command command{};
    command.type = CommandType::kFrozen;
    command.enabled = frozen;
    xQueueSend(command_queue_, &command, 0);
}

bool DualEyeDisplay::SetStyle(const char* name) {
    const EyeStyle* style = EyeStyleFind(name);
    if (style == nullptr) {
        return false;
    }
    if (command_queue_ == nullptr) return false;
    Command command{};
    command.type = CommandType::kStyle;
    command.style = style;
    return xQueueSend(command_queue_, &command, 0) == pdTRUE;
}

void DualEyeDisplay::SetBacklightPercent(int percent) {
    // Backlight is driven from the board (LEDC); kept for step 4 dimming.
    (void)percent;
}

void DualEyeDisplay::RenderTaskEntry(void* arg) { static_cast<DualEyeDisplay*>(arg)->RenderLoop(); }

bool DualEyeDisplay::OnTransferDone(esp_lcd_panel_io_handle_t,
                                    esp_lcd_panel_io_event_data_t*, void* context) {
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(context), &woken);
    return woken == pdTRUE;
}

bool DualEyeDisplay::WaitForTransfers() {
    bool complete = true;
    for (int eye = 0; eye < 2; ++eye) {
        if (!transfer_pending_[eye]) continue;
        if (xSemaphoreTake(transfer_done_[eye], pdMS_TO_TICKS(kTransferTimeoutMs)) == pdTRUE) {
            transfer_pending_[eye] = false;
        } else {
            ++transfer_errors_;
            ESP_LOGE(TAG, "DMA timeout frame=%u eye=%d after %dms; holding source buffer",
                     frame_sequence_, eye, kTransferTimeoutMs);
            complete = false;
        }
    }
    return complete;
}

void DualEyeDisplay::RenderLoop() {
    // Temporary diagnostics for the standby-tremble hunt: every ~120
    // frames print average/max frame time plus the compositor pose state.
    // If the pose is static while intervals jitter, the cause is pacing /
    // panel delivery, not animation.
    int64_t window_start_us = esp_timer_get_time();
    uint32_t window_frames = 0;
    int64_t window_max_us = 0;
    uint32_t window_symmetric = 0;
    while (true) {
        const int64_t frame_start_us = esp_timer_get_time();
        TickType_t frame_start = xTaskGetTickCount();
        const uint32_t rendered_before = dbg_rendered_;
        const bool symmetric = RenderFrame();
        const bool rendered = dbg_rendered_ != rendered_before;
        const int64_t frame_us = esp_timer_get_time() - frame_start_us;
        if (frame_us > window_max_us) {
            window_max_us = frame_us;
        }
        if (symmetric) {
            ++window_symmetric;
        }
        ++window_frames;
        if (window_frames >= 120) {
            char state_buf[192];
            compositor_.DebugState(state_buf, sizeof(state_buf));
            ESP_LOGI(TAG,
                     "frame avg %lld ms max %lld ms symmetric %u/120 rendered %u/120 rows %u/%u | "
                     "%s | per-loop tick %lld renderL %lld right %lld swap %lld push+wait %lld ms errors=%u",
                     (long long)((esp_timer_get_time() - window_start_us) / 1000 /
                                 (int64_t)window_frames),
                     (long long)(window_max_us / 1000), window_symmetric, dbg_rendered_,
                     dbg_rows_[0], dbg_rows_[1], state_buf,
                     (long long)(dbg_us_[0] / 1000 / window_frames),
                     (long long)(dbg_us_[1] / 1000 / window_frames),
                     (long long)(dbg_us_[2] / 1000 / window_frames),
                     (long long)(dbg_us_[3] / 1000 / window_frames),
                     (long long)(dbg_us_[4] / 1000 / window_frames), transfer_errors_);
            window_start_us = esp_timer_get_time();
            window_frames = 0;
            window_max_us = 0;
            window_symmetric = 0;
            dbg_rendered_ = 0;
            dbg_rows_[0] = dbg_rows_[1] = 0;
            for (auto& v : dbg_us_) v = 0;
        }

        // Uniform per-path cadence (see kMirrorFrameMs/kDualFrameMs):
        // rendered frames wait out their path period; standby skip
        // iterations keep the 60ms loop. If a frame overruns its period
        // (CPU spike), leave one tick for the idle task instead of spinning.
        TickType_t elapsed = xTaskGetTickCount() - frame_start;
        const int blink_period = frame_cached_ ? kCachedBlinkFrameMs : kBlinkFrameMs;
        const int period_ms = rendered ? (compositor_.IsBlinking() ? blink_period
                                                                   : (symmetric ? kMirrorFrameMs
                                                                              : kDualFrameMs))
                                       : (symmetric ? kStaticLoopMs : kDualFrameMs);
        TickType_t period = pdMS_TO_TICKS(period_ms);
        vTaskDelay(elapsed < period ? period - elapsed : 1);
    }
}

void DualEyeDisplay::ApplyPendingCommands() {
    if (command_queue_ == nullptr) {
        return;
    }
    Command command{};
    while (xQueueReceive(command_queue_, &command, 0) == pdTRUE) {
        // A short burst around commands captures expression entry/exit without
        // logging every blink frame indefinitely.
        diagnostic_frames_ = 4;
        switch (command.type) {
            case CommandType::kEmotion:
                compositor_.ApplyEmotion(command.emotion, command.duration_ms, command.intensity);
                break;
            case CommandType::kGaze:
                compositor_.SetGazeAngle(command.value);
                break;
            case CommandType::kMode:
                compositor_.SetMode(command.mode);
                break;
            case CommandType::kFrozen:
                compositor_.SetFrozen(command.enabled);
                break;
            case CommandType::kStyle:
                compositor_.SetStyle(command.style);
                break;
        }
    }
}

void DualEyeDisplay::PrepareBlinkCache() {
    // All DMA has drained here. Build one eye image per loop at low priority.
    if (!compositor_.CanCacheBlink() || compositor_.IsBlinking()) return;
    if (blink_cache_ == nullptr) {
        const size_t level_bytes = (size_t)width_ * height_ * sizeof(uint16_t) * 2;
        const size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
#ifdef CONFIG_USE_CUSTOM_WAKE_WORD
        // Multinet7 wake-word model creation needs ~3MB of PSRAM. With the
        // default 1MB reserve the fine blink cache (3.9MB) wins the race and
        // model creation fails on psram alloc. Keep 3MB free here so the
        // cache falls back to compact levels (9) on custom-wake builds.
        constexpr size_t kPsramReserve = 3 * 1024 * 1024;
#else
        constexpr size_t kPsramReserve = 1024 * 1024;
#endif
        if (free_psram >= level_bytes * kBlinkFineLevels + kPsramReserve) {
            blink_cache_levels_ = kBlinkFineLevels;
        } else if (free_psram >= level_bytes * kBlinkCompactLevels + kPsramReserve) {
            blink_cache_levels_ = kBlinkCompactLevels;
        } else {
            return;
        }
        // Leave PSRAM for audio/network; never fall back to internal SRAM.
        size_t bytes = level_bytes * blink_cache_levels_;
        blink_cache_ = static_cast<uint16_t*>(heap_caps_aligned_alloc(
            kFrameBufferAlignment, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (blink_cache_ == nullptr && blink_cache_levels_ == kBlinkFineLevels &&
            free_psram >= level_bytes * kBlinkCompactLevels + kPsramReserve) {
            blink_cache_levels_ = kBlinkCompactLevels;
            bytes = level_bytes * blink_cache_levels_;
            blink_cache_ = static_cast<uint16_t*>(heap_caps_aligned_alloc(
                kFrameBufferAlignment, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        }
        if (blink_cache_ == nullptr) {
            blink_cache_levels_ = 0;
            return;
        }
        ESP_LOGI(TAG,
                 "blink cache allocated %u bytes in PSRAM, levels=%u free_before=%u reserve=%u",
                 (unsigned)bytes, blink_cache_levels_, (unsigned)free_psram,
                 (unsigned)kPsramReserve);
    }
    const uint64_t key = compositor_.PoseFingerprint(false);
    if (key != blink_cache_key_) {
        blink_cache_key_ = key;
        blink_cache_ready_ = 0;
    }
    if (blink_cache_ready_ >= 2 * blink_cache_levels_) return;
    compositor_.DeferBlink(esp_timer_get_time());
    const unsigned level = blink_cache_ready_ / 2;
    const EyeSide side = blink_cache_ready_ % 2 == 0 ? EyeSide::kLeft : EyeSide::kRight;
    compositor_.RenderBlinkFrame(
        blink_cache_ + (size_t)blink_cache_ready_ * width_ * height_, side,
        (float)level / (blink_cache_levels_ - 1));
    if (++blink_cache_ready_ == 2 * blink_cache_levels_) {
        ESP_LOGI(TAG, "blink cache ready mode=%d levels=%u, playback target=%dms",
                 (int)compositor_.Mode(), blink_cache_levels_, kCachedBlinkFrameMs);
    }
}

void DualEyeDisplay::FlushBlinkDiagnostics() {
    if (blink_sample_count_ == 0) return;
    char state[192];
    compositor_.DebugState(state, sizeof(state));
    ESP_LOGI(TAG, "blink trace samples=%u dropped=%u (deferred until reopen) | %s",
             blink_sample_count_, blink_samples_dropped_, state);
    for (unsigned i = 0; i < blink_sample_count_; ++i) {
        const BlinkSample& s = blink_samples_[i];
        ESP_LOGI(TAG,
                 "blink #%u open=%u/1000 tick_gap=%ums rasterL=%ums composeR=%ums "
                 "submit=%u/%ums wait=%ums total=%ums gap=%ums prio=2 cache=%d level=%u/%u",
                 (unsigned)s.sequence, (unsigned)s.openness, (unsigned)s.tick_gap,
                 (unsigned)s.raster_left, (unsigned)s.compose_right, (unsigned)s.submit[0],
                 (unsigned)s.submit[1], (unsigned)s.transfer_wait, (unsigned)s.total,
                 (unsigned)s.gap, s.cached, (unsigned)s.cache_level,
                 (unsigned)s.cache_levels);
    }
    blink_sample_count_ = 0;
    blink_samples_dropped_ = 0;
}

bool DualEyeDisplay::RenderFrame() {
    frame_cached_ = false;
    frame_cache_level_ = 0;
    if (framebuffers_[0][0] == nullptr || framebuffers_[1][0] == nullptr) {
        vTaskDelay(pdMS_TO_TICKS(kFrameIntervalMs));
        return true;
    }

    // A timed-out transfer remains pending. Do not Tick, render, compare, or
    // reuse either buffer until its completion notification has arrived.
    if (!WaitForTransfers()) {
        has_frame_ = false;
        have_prev_ = false;
        return true;
    }

    ApplyPendingCommands();
    const int64_t frame_t0 = esp_timer_get_time();
    const int64_t tick_gap_us = last_tick_us_ > 0 ? frame_t0 - last_tick_us_ : 0;
    last_tick_us_ = frame_t0;
    const bool was_blinking = compositor_.IsBlinking();
    compositor_.Tick(frame_t0);
    const int64_t tick_t1 = esp_timer_get_time();
    dbg_us_[0] += (uint64_t)(tick_t1 - frame_t0);

    // Static-pose skip: if nothing that affects pixels changed since the
    // last pushed frame (standby is exactly this), the panels already show
    // the correct image - re-rendering and re-pushing it 16 times a second
    // only adds CPU load and pacing jitter. Blink starts, expression
    // animations and style changes all change the fingerprint and render.
    const uint64_t fingerprint = compositor_.PoseFingerprint();
    if (has_frame_ && fingerprint == last_fingerprint_) {
        if (!compositor_.IsBlinking()) FlushBlinkDiagnostics();
        PrepareBlinkCache();
        return compositor_.EyesSymmetric();
    }
    ++dbg_rendered_;
    ++frame_sequence_;

    fb_index_ ^= 1;
    uint16_t* fb_left = framebuffers_[0][fb_index_];
    uint16_t* fb_right = framebuffers_[1][fb_index_];

    // Symmetric fast path: when both eyes share the same pose, render the
    // left eye once, mirror it into the right buffer, then repaint the
    // right iris (gaze/highlights are screen-space and must not mirror).
    // Rendering two full frames per tick roughly halved the frame rate and
    // made pacing irregular enough to read as trembling even for a static
    // pose; asymmetric expressions (wink, squint, jelly shake) still
    // render per-eye below. Pushing the identical frame to both panels
    // (the previous shortcut) was wrong: tilt, lid slope and accessory
    // anchors are nose-relative and must mirror between the eyes.
    const bool symmetric = compositor_.EyesSymmetric();
    // Include the final fully-open frame (Tick ends the blink on that frame).
    const bool blink_frame = was_blinking || compositor_.IsBlinking();
    const UBaseType_t render_priority = uxTaskPriorityGet(nullptr);
    // Audio tasks run above priority 2. Give only visible blink frames a
    // small scheduling boost so LVGL cannot add another time slice between
    // rasterization and panel submission. Restore priority before returning.
    if (blink_frame) {
        vTaskPrioritySet(nullptr, 2);
    }
    // Half-resolution path in conversation modes (listening/speaking/
    // thinking): at priority 1 the AFE/opus chain preempts the eye task
    // for long stretches, and a full-res frame's ~86ms of CPU presents
    // 200ms+ late and irregularly (judder). Quarter-pixel rendering cuts
    // CPU ~4x so frames present near their period even under preemption;
    // the 2x nearest upscale is chunky but timing-clean. Idle (standby,
    // MCP panel tests) stays full resolution.
    // Half-res experiment (v2.27) disabled: with the speaking freeze in
    // place there is little left to gain, and the 2x pixelation read as
    // deformation in conversation. Knob kept for a possible B revisit.
    constexpr bool kHalfResConversation = false;
    const bool half_res = kHalfResConversation && compositor_.Mode() != EyeMode::kIdle &&
                          width_ == height_ && half_fbs_[0] != nullptr && half_fbs_[1] != nullptr;
    const int res = half_res ? width_ / 2 : 0;
    const int mw = half_res ? width_ / 2 : width_;
    uint16_t* dst_left = half_res ? half_fbs_[0] : fb_left;
    uint16_t* dst_right = half_res ? half_fbs_[1] : fb_right;
    const bool use_blink_cache = blink_cache_ != nullptr && !half_res && blink_frame &&
                                 compositor_.CanCacheBlink() &&
                                 blink_cache_ready_ == 2 * blink_cache_levels_ &&
                                 compositor_.PoseFingerprint(false) == blink_cache_key_;
    if (use_blink_cache) {
        const unsigned level = (unsigned)(compositor_.Openness() * (blink_cache_levels_ - 1) + 0.5f);
        frame_cache_level_ = level;
        memcpy(fb_left, blink_cache_ + (size_t)(level * 2) * width_ * height_,
               (size_t)width_ * height_ * sizeof(uint16_t));
        memcpy(fb_right, blink_cache_ + (size_t)(level * 2 + 1) * width_ * height_,
               (size_t)width_ * height_ * sizeof(uint16_t));
        frame_cached_ = true;
    } else {
        compositor_.RenderEye(dst_left, EyeSide::kLeft, !half_res, res);
        if (!symmetric) {
            compositor_.RenderEye(dst_right, EyeSide::kRight, !half_res, res);
        } else {
            for (int y = 0; y < (half_res ? height_ / 2 : height_); ++y) {
                const uint16_t* src = dst_left + (size_t)y * mw;
                uint16_t* dst = dst_right + (size_t)y * mw;
                for (int x = 0; x < mw; ++x) {
                    dst[x] = src[mw - 1 - x];
                }
            }
            compositor_.RedrawIris(dst_right, EyeSide::kRight, !half_res, res);
        }
        if (half_res) {
            Upscale2x(half_fbs_[0], fb_left, width_, width_ / 2);
            Upscale2x(half_fbs_[1], fb_right, width_, width_ / 2);
        }
    }
    const int64_t render_t2 = esp_timer_get_time();
    dbg_us_[1] += (uint64_t)(render_t2 - tick_t1);
    const int64_t right_t3 = esp_timer_get_time();
    dbg_us_[2] += (uint64_t)(right_t3 - render_t2);

    // Byte swap happens at store time inside RenderEye/RedrawIris (the old
    // separate full-frame pass cost ~9ms over PSRAM per frame).
    const int64_t swap_t4 = esp_timer_get_time();
    dbg_us_[3] += (uint64_t)(swap_t4 - right_t3);

    // Compare only against a successfully transferred frame. Full refresh is
    // the current diagnostic baseline; identical poses still skip rendering.
    const uint16_t* prev_left = framebuffers_[0][fb_index_ ^ 1];
    const uint16_t* prev_right = framebuffers_[1][fb_index_ ^ 1];
    int band_l0 = 0, band_l1 = height_ - 1, band_r0 = 0, band_r1 = height_ - 1;
    if (kPartialRefresh && have_prev_) {
        auto changed_band = [this](const uint16_t* cur, const uint16_t* prev, int& y0, int& y1) {
            y0 = height_;
            y1 = -1;
            const size_t row_bytes = (size_t)width_ * sizeof(uint16_t);
            for (int y = 0; y < height_; ++y) {
                if (memcmp(cur + (size_t)y * width_, prev + (size_t)y * width_, row_bytes) != 0) {
                    if (y < y0) y0 = y;
                    y1 = y;
                }
            }
            if (y1 >= 0) {
                if (y0 > 0) --y0;
                if (y1 < height_ - 1) ++y1;
            }
        };
        changed_band(fb_left, prev_left, band_l0, band_l1);
        changed_band(fb_right, prev_right, band_r0, band_r1);
    }
    dbg_rows_[0] += (uint32_t)(band_l1 >= band_l0 ? band_l1 - band_l0 + 1 : 0);
    dbg_rows_[1] += (uint32_t)(band_r1 >= band_r0 ? band_r1 - band_r0 + 1 : 0);

    if (lock_ != nullptr) {
        xSemaphoreTakeRecursive(lock_, portMAX_DELAY);
    }
    const int starts[2] = {band_l0, band_r0};
    const int ends[2] = {band_l1 + 1, band_r1 + 1};
    const uint16_t* buffers[2] = {fb_left, fb_right};
    int64_t transfer_start_us[2] = {};
    int64_t submit_us[2] = {};
    bool submitted[2] = {false, false};
    bool success = true;
    // Submit the right panel before explicitly waiting for completion. Its
    // address-window commands may still block on the shared SPI bus; this
    // removes the extra semaphore wake between submissions, not wire time.
    for (int eye = 0; eye < 2; ++eye) {
        if (panels_[eye] == nullptr || ends[eye] <= starts[eye]) continue;
        const int64_t submit_start_us = esp_timer_get_time();
        const esp_err_t err = esp_lcd_panel_draw_bitmap(
            panels_[eye], 0, starts[eye], width_, ends[eye],
            buffers[eye] + (size_t)starts[eye] * width_);
        transfer_start_us[eye] = esp_timer_get_time();
        submit_us[eye] = transfer_start_us[eye] - submit_start_us;
        if (err != ESP_OK) {
            ++transfer_errors_;
            ESP_LOGE(TAG, "draw failed frame=%u eye=%d rows=[%d,%d) error=%s",
                     frame_sequence_, eye, starts[eye], ends[eye], esp_err_to_name(err));
            success = false;
            break;
        }
        transfer_pending_[eye] = true;
        submitted[eye] = true;
    }
    const int64_t wait_start_us = esp_timer_get_time();
    if (!WaitForTransfers()) {
        success = false;
    }
    const int64_t transfers_done_us = esp_timer_get_time();
    int64_t transfer_us[2] = {};
    for (int eye = 0; eye < 2; ++eye) {
        if (submitted[eye]) transfer_us[eye] = transfers_done_us - transfer_start_us[eye];
    }
    if (lock_ != nullptr) {
        xSemaphoreGiveRecursive(lock_);
    }
    dbg_us_[4] += (uint64_t)(esp_timer_get_time() - swap_t4);
    has_frame_ = success;
    have_prev_ = success;
    if (success) last_fingerprint_ = fingerprint;
    const int64_t present_us = esp_timer_get_time();
    if (blink_frame) {
        if (blink_sample_count_ < sizeof(blink_samples_) / sizeof(blink_samples_[0])) {
            auto ms = [](int64_t us) -> uint16_t {
                return (uint16_t)(us / 1000 > 65535 ? 65535 : us / 1000);
            };
            BlinkSample& s = blink_samples_[blink_sample_count_++];
            s.sequence = frame_sequence_;
            s.tick_gap = ms(tick_gap_us);
            s.raster_left = ms(render_t2 - tick_t1);
            s.compose_right = ms(right_t3 - render_t2);
            s.submit[0] = ms(submit_us[0]);
            s.submit[1] = ms(submit_us[1]);
            s.transfer_wait = ms(transfers_done_us - wait_start_us);
            s.total = ms(present_us - frame_t0);
            s.gap = ms(last_present_us_ > 0 ? present_us - last_present_us_ : 0);
            s.openness = (uint16_t)(compositor_.Openness() * 1000.0f + 0.5f);
            s.cached = frame_cached_;
            s.cache_level = (uint8_t)frame_cache_level_;
            s.cache_levels = (uint8_t)blink_cache_levels_;
        } else {
            ++blink_samples_dropped_;
        }
    }
    if ((!blink_frame && (diagnostic_frames_ > 0 || present_us - frame_t0 > 250000)) ||
        !success) {
        if (diagnostic_frames_ > 0) --diagnostic_frames_;
        char state[192];
        compositor_.DebugState(state, sizeof(state));
        ESP_LOGI(TAG,
                 "present #%u ok=%d path=%s refresh=%s blink_frame=%d rows=[%d,%d)/[%d,%d) "
                 "tick_gap=%lldms rasterL=%lldms composeR=%lldms submit=%lld/%lldms "
                 "done-submit=%lld/%lldms total=%lldms gap=%lldms prio=%u | %s",
                 frame_sequence_, success, symmetric ? "mirror" : "dual",
                 kPartialRefresh ? "partial" : "full", blink_frame,
                 starts[0], ends[0], starts[1], ends[1],
                 (long long)(tick_gap_us / 1000),
                 (long long)((render_t2 - tick_t1) / 1000),
                 (long long)((right_t3 - render_t2) / 1000),
                 (long long)(submit_us[0] / 1000), (long long)(submit_us[1] / 1000),
                 (long long)(transfer_us[0] / 1000), (long long)(transfer_us[1] / 1000),
                 (long long)((present_us - frame_t0) / 1000),
                 (long long)(last_present_us_ > 0 ? (present_us - last_present_us_) / 1000 : 0),
                 (unsigned)uxTaskPriorityGet(nullptr), state);
    }
    if (success) last_present_us_ = present_us;
    if (blink_frame) {
        vTaskPrioritySet(nullptr, render_priority);
    }
    if (!compositor_.IsBlinking()) FlushBlinkDiagnostics();
    return symmetric;
}
