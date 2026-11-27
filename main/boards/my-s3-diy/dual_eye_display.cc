#include "dual_eye_display.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

#include <cstring>

#define TAG "DualEye"

namespace {

// GC9A01 expects the high byte of each RGB565 pixel first.
#define EYE_SWAP_BYTES 1

// The per-pixel renderer plus one panel's SPI transfer costs ~50 ms. With
// subtitles off the OLED is event-driven, so 60 ms is a reasonable compromise:
// ~16 fps eyes while still leaving CPU1 time for LVGL status updates.
constexpr int kFrameIntervalMs = 60;

// The LCD SPI driver reads this buffer directly from PSRAM. Match its DMA
// alignment so it never has to allocate and copy a second frame buffer.
constexpr size_t kFrameBufferAlignment = 64;

}  // namespace

DualEyeDisplay::DualEyeDisplay(esp_lcd_panel_handle_t left, esp_lcd_panel_handle_t right, int width,
                               int height)
    : compositor_(width, height) {
    width_ = width;
    height_ = height;
    panels_[0] = left;
    panels_[1] = right;

    lock_ = xSemaphoreCreateRecursiveMutex();

    const size_t fb_size = (size_t)width * height * sizeof(uint16_t);
    for (int i = 0; i < 2; ++i) {
        framebuffers_[i] = static_cast<uint16_t*>(heap_caps_aligned_alloc(
            kFrameBufferAlignment, fb_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (framebuffers_[i] == nullptr) {
            // Fall back to internal RAM rather than going blind.
            framebuffers_[i] = static_cast<uint16_t*>(
                heap_caps_aligned_alloc(kFrameBufferAlignment, fb_size, MALLOC_CAP_8BIT));
        }
        if (framebuffers_[i] == nullptr) {
            ESP_LOGE(TAG, "Failed to allocate eye framebuffer %d (%u bytes)", i, (unsigned)fb_size);
            return;
        }
        memset(framebuffers_[i], 0, fb_size);
    }

    // Keep CPU0 free for the application, protocol and audio tasks. CPU1 also
    // runs the LVGL task (priority 1), so use the same priority and let the two
    // time-slice instead of letting the eye task block OLED updates.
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
    for (auto& fb : framebuffers_) {
        if (fb != nullptr) {
            heap_caps_free(fb);
            fb = nullptr;
        }
    }
    if (lock_ != nullptr) {
        vSemaphoreDelete(lock_);
        lock_ = nullptr;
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
    return compositor_.ApplyEmotion(emotion);
}

bool DualEyeDisplay::SetEmotion(const char* emotion, int duration_ms) {
    return compositor_.ApplyEmotion(emotion, duration_ms);
}

void DualEyeDisplay::SetGazeAngle(float degrees) { compositor_.SetGazeAngle(degrees); }

void DualEyeDisplay::SetMode(EyeMode mode) { compositor_.SetMode(mode); }

bool DualEyeDisplay::SetStyle(const char* name) {
    const EyeStyle* style = EyeStyleFind(name);
    if (style == nullptr) {
        return false;
    }
    compositor_.SetStyle(style);
    return true;
}

void DualEyeDisplay::SetBacklightPercent(int percent) {
    // Backlight is driven from the board (LEDC); kept for step 4 dimming.
    (void)percent;
}

void DualEyeDisplay::RenderTaskEntry(void* arg) { static_cast<DualEyeDisplay*>(arg)->RenderLoop(); }

void DualEyeDisplay::RenderLoop() {
    while (true) {
        TickType_t frame_start = xTaskGetTickCount();
        RenderFrame();

        // If a frame takes longer than the target period, vTaskDelayUntil()
        // would return immediately and the priority-4 render task would starve
        // IDLE0, tripping the task watchdog every 10 s. Always leave at least
        // one tick for the idle task.
        TickType_t elapsed = xTaskGetTickCount() - frame_start;
        TickType_t period = pdMS_TO_TICKS(kFrameIntervalMs);
        vTaskDelay(elapsed < period ? period - elapsed : 1);
    }
}

void DualEyeDisplay::RenderFrame() {
    if (framebuffers_[0] == nullptr || framebuffers_[1] == nullptr) {
        vTaskDelay(pdMS_TO_TICKS(kFrameIntervalMs));
        return;
    }

    const int64_t now = esp_timer_get_time();
    compositor_.Tick(now);

    fb_index_ ^= 1;
    uint16_t* fb = framebuffers_[fb_index_];
    compositor_.Render(fb);

#if EYE_SWAP_BYTES
    const size_t count = (size_t)width_ * height_;
    for (size_t i = 0; i < count; ++i) {
        fb[i] = (uint16_t)((fb[i] >> 8) | (fb[i] << 8));
    }
#endif

    if (lock_ != nullptr) {
        xSemaphoreTakeRecursive(lock_, portMAX_DELAY);
    }
    for (auto panel : panels_) {
        if (panel != nullptr) {
            // Same buffer for both panels: the pixels are already byte-swapped
            // and must stay untouched until the transfers have drained.
            esp_lcd_panel_draw_bitmap(panel, 0, 0, width_, height_, fb);
        }
    }
    if (lock_ != nullptr) {
        xSemaphoreGiveRecursive(lock_);
    }
}
