// config.h first: it carries DUAL_MIC_LOG_RAW_DIAG, and the header only falls
// back to the default when the build did not define it.
#include "config.h"

#include "dual_mic_audio_codec.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#define TAG "DualMicAudio"

namespace {
constexpr float kSpeedOfSound = 343.0f;
constexpr float kPi = 3.14159265f;
constexpr float kRadToDeg = 180.0f / kPi;
// 0.55, not 0.35: a stationary talker on the left side of the array sits at a
// bearing where the correlation peak is flat-topped, so conf routinely falls to
// 0.34..0.50 while the peak position is already garbage. Those frames do reach
// 0.35 and used to poison angle_history_ (one measurement had med=-34.4 next to
// raw=26.0, a 60 deg split inside a single window). Trustworthy frames in the
// same recording all read 0.68..0.90, so the gate belongs between those bands.
constexpr float kMinConfidence = 0.55f;
constexpr float kMinRms = 40.0f;
constexpr float kMaxRmsRatio = 2.5f;
// 3, not 5. Full duplex means the user can start talking while the assistant
// is still speaking, and the head is expected to turn as they start. Five
// consecutive valid windows is 800 ms, and one window at conf 0.52 in the
// middle restarts the count: the log showed 0.92 / 0.61 / 0.69 / 0.78 then
// 0.52, i.e. four good windows thrown away, so the horn only moved about a
// second after the user opened their mouth. Three windows is 480 ms and the
// per-window confidence gate plus the median still reject the bad frames.
constexpr int kMinValidRuns = 3;
constexpr int kLogIntervalMs = 500;
// While the amplifier is playing, both microphones hear the assistant's own
// voice. The echo canceller does not remove it completely and what survives
// still clears VAD and every DOA gate, so the correlator locks onto the speaker
// and steers the pan towards it.
//
// Write() arms this counter and Read() drains it; a plain int is enough because
// a value a few frames stale only keeps the DOA quiet a little longer, which is
// the safe direction. Read() hands the worker 80 mic frames per call, so 2400
// frames is 30 calls - about 300 ms, comfortably longer than the room decay
// after the last playback frame.
// 1200 frames is 75 ms of audio, i.e. about 150 ms of wall time at the rate
// Read() drains it. 2400 was chosen to cover a long room decay, but it also
// delays the head after every interruption: the user finishes a phrase over
// the assistant's TTS and the correlator stays deaf for another 150-300 ms on
// top of the lock's own confirmation time. The amplifier edge is already
// covered by the dropped reads in EnableOutput(), so a shorter tail is enough.
constexpr int kPlaybackSuppressFrames = 1200;
// Distance the best peak must keep from any other local maximum. A talker in
// a reverberant room produces several near-equal peaks; averaging those turns
// the bearing into noise, so they are dropped instead of smoothed. The
// exclusion covers the main lobe itself: at 0 deg the peak is flat-topped and
// its own shoulders must not count as rivals, otherwise every broadside
// measurement would be rejected as ambiguous.
// 0.15, not 0.06: the frames that made the servo swing had prom=0.14, i.e. the
// winner barely beat its rivals. A real bearing in this room shows prom 0.45+.
constexpr float kMinPeakProminence = 0.15f;
constexpr int kPeakRivalDistance = 4;

// Servo-facing target lock: reject outliers, then move slowly toward the
// median of recent valid bearings. Invalid windows hold the previous target.
// 0.62: stricter than kMinConfidence, because a sample that only just qualifies
// still drags the target median. The 0.40..0.50 band is exactly where the bad
// readings cluster.
constexpr float kLockConfidence = 0.62f;
constexpr float kLockMaxRatio = 2.0f;
// 10 deg, not 5: a fixed talker reads +-5..10 deg of jitter (1 sample of a
// 130 mm array at 16 kHz is 9.45 deg), and with the servo tracking 1:1 a 5 deg
// deadband let that jitter through as a visible buzz. 10 deg still tracks a
// walk across the front (the +-60 deg walk moves the target in steps of 20 deg
// or more) while suppressing the standstill hum.
//
// The deadband is also the minimum move size: see kLockMinStepDeg.
constexpr float kLockDeadbandDeg = 10.0f;
constexpr float kLockSlewDegPerSec = 12.0f;
// Every confirmed move covers at least one deadband, even when the slew-rate
// budget for the elapsed time is smaller. A 30 deg error taken as 16 bites of
// 1.9 deg meant the pan task (100 ms beat) applied a fresh, larger position on
// almost every tick, so the horn crept for 2.5 s and never settled - that
// continuous creep was the buzz and the small reverse twitch. One deadband per
// confirmed move settles the servo once, then the deadband holds it still.
constexpr float kLockMinStepDeg = 10.0f;
// Confirmations required before a move beyond the deadband is honoured. Each
// Compute() runs on a fresh 160 ms window, so 2 runs need the same out-of-band
// direction to persist for at least two windows before the horn follows it.
constexpr int kLockConfirmRuns = 2;
// A silence gap longer than this starts a new utterance: drop the previous
// target lock so a short phrase is not dragged toward the old bearing.
constexpr int kUtteranceGapMs = 1000;

// Maps the raw array angle (0 = broadside, positive = right-hand mic side)
// into the published bearing frame described in config.h.
inline float ToBearingFrame(float angle_deg) {
    float bearing = DOA_BEARING_SIGN * angle_deg + DOA_BEARING_OFFSET_DEG;
    if (bearing > 180.0f) {
        bearing -= 360.0f;
    } else if (bearing < -180.0f) {
        bearing += 360.0f;
    }
    return bearing;
}
}  // namespace

void DualMicDoaProcessor::Init(int sample_rate, int mic_distance_mm) {
    sample_rate_ = sample_rate;
    mic_distance_mm_ = std::max(10, std::min(500, mic_distance_mm));
    const float distance_m = mic_distance_mm_ / 1000.0f;
    const float max_delay = distance_m / kSpeedOfSound * sample_rate_;
    max_lag_ = static_cast<int>(ceilf(max_delay)) + 1;
    max_lag_ = std::max(2, std::min(kMaxLag, max_lag_));

    queue_ = xQueueCreate(kQueueLength, sizeof(Frame));
    if (queue_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create DOA queue");
        return;
    }
    xTaskCreatePinnedToCore(TaskEntry, "doa_worker", 4096, this, 2, &task_, 1);
    ESP_LOGI(TAG, "DOA worker ready: rate=%d dist=%dmm max_lag=%d", sample_rate_,
             mic_distance_mm_, max_lag_);
}

void DualMicDoaProcessor::Deinit() {
    if (task_ != nullptr) {
        vTaskDelete(task_);
        task_ = nullptr;
    }
    if (queue_ != nullptr) {
        vQueueDelete(queue_);
        queue_ = nullptr;
    }
}

void DualMicDoaProcessor::SetVoiceActive(bool active) {
    const TickType_t now = xTaskGetTickCount();
    const bool was_active = voice_active_.exchange(active);
    if (active && !was_active) {
        reset_window_.store(true);
        angle_history_count_ = 0;
        angle_history_index_ = 0;
        utterance_samples_ = 0;
        // Drop the previous utterance's centre estimate as well. Otherwise the
        // log shows the old median (and the old smoothed value) for the first
        // few hundred ms of a new phrase, which reads like a sudden jump to the
        // previous seat and back.
        median_angle_ = 0.0f;
        smoothed_angle_ = 0.0f;
        // Never let a confirmation streak cross an utterance boundary: the next
        // phrase must earn its own two windows before the horn moves again.
        overshoot_runs_ = 0;
        if (last_silence_ticks_ == 0 ||
            (now - last_silence_ticks_) > pdMS_TO_TICKS(kUtteranceGapMs)) {
            lock_initialized_ = false;
        }
    } else if (!active && was_active) {
        // Remember when the silence began so the next speech onset can tell a
        // brief pause inside one phrase from a genuinely new utterance.
        last_silence_ticks_ = now;
    }
    if (!active) {
        valid_count_ = 0;
    }
}

void DualMicDoaProcessor::InvalidateForPlayback() {
    // Same reset as a fresh utterance, minus the target: the horn keeps the
    // seat it already found while the speaker plays. Without dropping the
    // measurement state the first windows after the playback would still be
    // mixed with echo frames and the lock would land on whatever that mixture
    // correlates with.
    reset_window_.store(true);
    valid_count_ = 0;
    angle_history_count_ = 0;
    angle_history_index_ = 0;
    utterance_samples_ = 0;
    median_angle_ = 0.0f;
    smoothed_angle_ = 0.0f;
    overshoot_runs_ = 0;
}

void DualMicDoaProcessor::Feed(const int32_t* interleaved, int slots) {
    if (queue_ == nullptr || interleaved == nullptr) {
        return;
    }
    const int frames = slots / 2;
    if (frames <= 0 || frames > kFramesPerFeed) {
        return;
    }

    Frame frame;
    frame.frames = frames;
    for (int i = 0; i < frames; ++i) {
        frame.left[i] = interleaved[i * 2];
        frame.right[i] = interleaved[i * 2 + 1];
    }
    if (xQueueSend(queue_, &frame, 0) != pdTRUE) {
        ++dropped_frames_;
    }
}

void DualMicDoaProcessor::TaskEntry(void* arg) {
    static_cast<DualMicDoaProcessor*>(arg)->Task();
}

void DualMicDoaProcessor::Task() {
    Frame frame;
    for (;;) {
        if (xQueueReceive(queue_, &frame, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (reset_window_.exchange(false)) {
            window_count_ = 0;
            process_counter_ = 0;
            valid_count_ = 0;
            last_lock_ticks_ = xTaskGetTickCount();
        }
        if (!voice_active_.load()) {
#if DUAL_MIC_LOG_IDLE_LEVEL
            // While idle, print the raw L/R mic level every ~3 s so a dead or
            // mis-wired microphone is visible before VAD/wake ever fires.
            const TickType_t now = xTaskGetTickCount();
            if (now - last_idle_log_ticks_ >= pdMS_TO_TICKS(3000)) {
                last_idle_log_ticks_ = now;
                float mean_l = 0.0f;
                float mean_r = 0.0f;
                for (int i = 0; i < frame.frames; ++i) {
                    mean_l += frame.left[i];
                    mean_r += frame.right[i];
                }
                const float n = std::max(frame.frames, 1);
                mean_l /= n;
                mean_r /= n;
                float ac_l = 0.0f;
                float ac_r = 0.0f;
                for (int i = 0; i < frame.frames; ++i) {
                    const float l = (float)frame.left[i] - mean_l;
                    const float r = (float)frame.right[i] - mean_r;
                    ac_l += l * l;
                    ac_r += r * r;
                }
                // AC (mean removed) is the real signal level; DC reveals a
                // large offset that would otherwise inflate a plain RMS.
                ESP_LOGI(TAG, "mic idle ac L=%.0f R=%.0f dc L=%.0f R=%.0f",
                         sqrtf(ac_l / n), sqrtf(ac_r / n), mean_l, mean_r);
            }
#endif
            // Keep draining the queue, but never compute/log DOA outside speech.
            continue;
        }

        if (window_count_ + frame.frames > kWindowFrames) {
            const int keep = kWindowFrames - frame.frames;
            memmove(left_window_, left_window_ + (kWindowFrames - keep),
                    keep * sizeof(int32_t));
            memmove(right_window_, right_window_ + (kWindowFrames - keep),
                    keep * sizeof(int32_t));
            window_count_ = keep;
        }
        memcpy(left_window_ + window_count_, frame.left, frame.frames * sizeof(int32_t));
        memcpy(right_window_ + window_count_, frame.right, frame.frames * sizeof(int32_t));
        window_count_ += frame.frames;

        if (window_count_ < kWindowFrames) {
            continue;
        }
        if ((++process_counter_ % 4) != 0) {
            continue;
        }
        Compute();
    }
}

void DualMicDoaProcessor::Compute() {
    const int w = window_count_;
    float mean_l = 0.0f;
    float mean_r = 0.0f;
    for (int i = 0; i < w; ++i) {
        mean_l += left_window_[i];
        mean_r += right_window_[i];
    }
    mean_l /= w;
    mean_r /= w;

    float corr[2 * kMaxLag + 1];
    int index = 0;
    float left_energy = 0.0f;
    float right_energy = 0.0f;
    for (int i = 0; i < w; ++i) {
        const float l = left_window_[i] - mean_l;
        const float r = right_window_[i] - mean_r;
        left_energy += l * l;
        right_energy += r * r;
    }

    for (int lag = -max_lag_; lag <= max_lag_; ++lag, ++index) {
        const int start = lag >= 0 ? 0 : -lag;
        const int end = lag >= 0 ? w - lag : w;
        float sum = 0.0f;
        float el = 0.0f;
        float er = 0.0f;
        for (int i = start; i < end; ++i) {
            const float l = left_window_[i] - mean_l;
            const float r = right_window_[i + lag] - mean_r;
            sum += l * r;
            el += l * l;
            er += r * r;
        }
        corr[index] = sum / sqrtf(el * er + 1e-6f);
    }

    int best_index = 0;
    for (int i = 1; i <= 2 * max_lag_; ++i) {
        if (corr[i] > corr[best_index]) {
            best_index = i;
        }
    }

    float delay = static_cast<float>(best_index - max_lag_);
    if (best_index > 0 && best_index < 2 * max_lag_) {
        const float y1 = corr[best_index - 1];
        const float y2 = corr[best_index];
        const float y3 = corr[best_index + 1];
        const float denom = y1 - 2.0f * y2 + y3;
        if (fabsf(denom) > 1e-6f) {
            delay += 0.5f * (y1 - y3) / denom;
        }
    }

    const float max_delay_samples =
        (mic_distance_mm_ / 1000.0f) / kSpeedOfSound * static_cast<float>(sample_rate_);

    const float confidence = corr[best_index];
    const float rms_l = sqrtf(left_energy / w);
    const float rms_r = sqrtf(right_energy / w);
    const float rms_lo = std::min(rms_l, rms_r);
    const float rms_hi = std::max(rms_l, rms_r);
    const float rms_ratio = rms_hi / std::max(rms_lo, 1.0f);
    // A correlation peak pinned beyond the physical maximum delay is not a real
    // bearing; reject it instead of feeding a bogus +-90 deg sample into the
    // lock, even when its confidence is high.
    const float integer_lag = static_cast<float>(best_index - max_lag_);
    const bool out_of_range = fabsf(integer_lag) > max_delay_samples;

    // Ambiguity check: the winner must beat every rival peak by a clear margin.
    float rival = -1.0f;
    for (int i = 0; i <= 2 * max_lag_; ++i) {
        const bool outside_peak = i < best_index - kPeakRivalDistance ||
                                  i > best_index + kPeakRivalDistance;
        if (outside_peak && corr[i] > rival) {
            rival = corr[i];
        }
    }
    const bool ambiguous = (confidence - rival) < kMinPeakProminence;

    const bool range_ok = !out_of_range;
    const bool conf_ok = confidence > kMinConfidence;
    const bool level_ok = rms_l > kMinRms && rms_r > kMinRms;
    const bool ratio_ok = rms_ratio < kMaxRmsRatio;
    const bool peak_ok = !ambiguous;
    const bool sample_valid =
        voice_active_.load() && range_ok && conf_ok && level_ok && ratio_ok && peak_ok;

    if (sample_valid) {
        ++valid_count_;
    } else {
        valid_count_ = 0;
    }
    const bool accepted = valid_count_ >= kMinValidRuns;

    // corr(lag) = sum L[n] * R[n + lag]. A source on the right reaches R
    // first, so L is delayed and the correlation peak appears at a negative
    // lag. Negate it to keep the published convention: positive = right.
    const float signed_delay = -delay;
    const float usable_delay =
        std::max(-max_delay_samples, std::min(max_delay_samples, signed_delay));

    float angle = smoothed_angle_;
    if (accepted) {
        const float sin_theta = usable_delay / max_delay_samples;
        angle = ToBearingFrame(asinf(sin_theta) * kRadToDeg);
        smoothed_angle_ += (angle - smoothed_angle_) * 0.35f;

        // Stop feeding the history once it is full. Later windows of the same
        // phrase read a few degrees closer to 0 every time (the 160 ms window
        // picks up more reverb, and reverb is diffuse), so a continuously
        // updated median made the horn turn out correctly and then creep ~20
        // deg back while the talker stood still. Freezing on the first
        // kAngleHistorySize accepted windows keeps the lock on the onset, which
        // is the least reverberant part of the phrase.
        if (confidence > kLockConfidence && rms_ratio < kLockMaxRatio &&
            utterance_samples_ < kAngleHistorySize) {
            ++utterance_samples_;
            angle_history_[angle_history_index_] = angle;
            angle_history_index_ = (angle_history_index_ + 1) % kAngleHistorySize;
            if (angle_history_count_ < kAngleHistorySize) {
                ++angle_history_count_;
            }
        }
    }

    const TickType_t now = xTaskGetTickCount();

    // Running median of the accepted angles seen so far in this utterance, so
    // the log shows a usable centre value even before 7 samples accumulate.
    if (angle_history_count_ > 0) {
        float med_buf[kAngleHistorySize];
        const int n = angle_history_count_;
        memcpy(med_buf, angle_history_, n * sizeof(float));
        std::nth_element(med_buf, med_buf + n / 2, med_buf + n);
        median_angle_ = med_buf[n / 2];
    }

    // Target lock: median of recent valid angles removes single-frame
    // outliers, then a deadband and slew limit keep a future servo from
    // chasing reflections. Invalid windows simply hold the previous target.
    if (angle_history_count_ == kAngleHistorySize) {
        float median_samples[kAngleHistorySize];
        memcpy(median_samples, angle_history_, sizeof(median_samples));
        std::nth_element(median_samples, median_samples + kAngleHistorySize / 2,
                         median_samples + kAngleHistorySize);
        const float median_angle = median_samples[kAngleHistorySize / 2];

        if (!lock_initialized_) {
            locked_angle_.store(median_angle);
            lock_initialized_ = true;
            last_lock_ticks_ = now;
            overshoot_runs_ = 0;
        } else {
            const float current = locked_angle_.load();
            const float delta = median_angle - current;
            if (fabsf(delta) < kLockDeadbandDeg) {
                // Inside the deadband the horn already points at the talker, so
                // a fresh median there is jitter, not a move. Clear the streak
                // instead of nudging, which is what stopped the reverse twitch.
                overshoot_runs_ = 0;
            } else if (++overshoot_runs_ < kLockConfirmRuns) {
                // Beyond the deadband but not yet confirmed by enough
                // consecutive windows: hold. A stationary talker on the left side
                // of the array alternates between medians ~12 deg apart (one
                // sample of a 130 mm bar is 9.45 deg), so a single window would
                // move the horn toward a reading that the next window cancels.
            } else {
                float dt_s = static_cast<float>(now - last_lock_ticks_) *
                             (portTICK_PERIOD_MS / 1000.0f);
                if (dt_s <= 0.0f || dt_s > 0.5f) {
                    dt_s = 0.04f;
                }
                // The slew budget alone is 1.9 deg per 160 ms window, so a 30 deg
                // error became ~16 separate writes. The pan task (100 ms beat) then
                // handed the servo a new, still-growing position on nearly every
                // tick: the horn crept for seconds and never parked, which is the
                // buzz and the small reverse twitch you saw. Floor the step at one
                // deadband so a confirmed move lands in one jump, after which the
                // deadband holds it still.
                //
                // The step also covers most of the remaining error. A flat
                // 10 deg floor needed four confirmed hops to cross a 40 deg
                // swing, and in realtime mode phrases arrive close together
                // (barge-in), so lock_initialized_ never resets and the horn
                // ended every phrase part-way: the log showed locked values
                // pinned to -3.5 / 6.5 / 16.5 / 26.5, i.e. exact multiples of
                // 10 deg away from the median, which with the 1.6 servo gain
                // is up to 16 deg of visible pointing error. 0.8 x delta lands
                // a 40 deg swing in two confirmed moves and a 12 deg one in a
                // single move, while the deadband still holds it still
                // afterwards.
                const float slew = kLockSlewDegPerSec * dt_s;
                const float reach = std::max(std::max(slew, kLockMinStepDeg),
                                             fabsf(delta) * 0.8f);
                const float step = std::min(fabsf(delta), reach);
                locked_angle_.store(current + (delta > 0.0f ? step : -step));
                last_lock_ticks_ = now;
                overshoot_runs_ = 0;
            }
        }
    }

    if (now - last_log_ticks_ < pdMS_TO_TICKS(kLogIntervalMs)) {
        return;
    }
    last_log_ticks_ = now;
    const float locked = locked_angle_.load();
    if (accepted) {
        ESP_LOGI(TAG,
                 "DOA angle=%.1f med=%.1f raw=%.1f delay=%.2f conf=%.2f prom=%.2f ratio=%.1f "
                 "dist=%dmm (+right)",
                 locked, median_angle_, angle, usable_delay, confidence,
                 confidence - rival, rms_ratio,
                 mic_distance_mm_);
    } else {
        const char* reason = !voice_active_.load() ? "idle"
                             : !range_ok        ? "range"
                             : !conf_ok         ? "conf"
                             : !peak_ok         ? "flat"
                             : !level_ok        ? "rms"
                             : !ratio_ok        ? "ratio"
                                                : "streak";
        ESP_LOGI(TAG,
                 "DOA suppressed reason=%s hold=%.1f med=%.1f raw=%.1f delay=%.2f conf=%.2f "
                 "prom=%.2f rms=%.0f/%.0f ratio=%.1f dist=%dmm",
                 reason, locked, median_angle_, angle, usable_delay, confidence,
                 confidence - rival, rms_l, rms_r, rms_ratio, mic_distance_mm_);
    }
}

DualMicAudioCodec::DualMicAudioCodec(int input_sample_rate, int output_sample_rate,
                                     gpio_num_t spk_bclk, gpio_num_t spk_ws,
                                     gpio_num_t spk_dout, gpio_num_t mic_sck,
                                     gpio_num_t mic_ws, gpio_num_t mic_din,
                                     int mic_distance_mm, float left_gain) {
    duplex_ = false;
    left_gain_ = std::max(0.5f, std::min(8.0f, left_gain));
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    // Keep the proven mono ASR path; DOA uses the raw stereo pair internally.
    input_channels_ = DUAL_MIC_PLAYBACK_REFERENCE ? 2 : 1;
    output_channels_ = 1;
    input_reference_ = DUAL_MIC_PLAYBACK_REFERENCE != 0;

    i2s_chan_config_t chan_cfg = {
        .id = XIAOZHI_I2S_PORT(0),
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, nullptr));

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)output_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
#if SOC_I2S_HW_VERSION_2
            .ext_clk_freq_hz = 0,
#endif
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_32BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_MONO,
            .slot_mask = I2S_STD_SLOT_LEFT,
            .ws_width = I2S_DATA_BIT_WIDTH_32BIT,
            .ws_pol = false,
            .bit_shift = true,
#if SOC_I2S_HW_VERSION_2
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false
#endif
        },
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = spk_bclk,
            .ws = spk_ws,
            .dout = spk_dout,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false},
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));

    chan_cfg.id = XIAOZHI_I2S_PORT(1);
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, nullptr, &rx_handle_));
    std_cfg.clk_cfg.sample_rate_hz = (uint32_t)input_sample_rate_;
    std_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    std_cfg.gpio_cfg.bclk = mic_sck;
    std_cfg.gpio_cfg.ws = mic_ws;
    std_cfg.gpio_cfg.dout = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.din = mic_din;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle_, &std_cfg));

    doa_band_left_.Init(static_cast<float>(input_sample_rate_));
    doa_band_right_.Init(static_cast<float>(input_sample_rate_));
    doa_.Init(input_sample_rate_, mic_distance_mm);
    // Reserve the playback reference ring regardless of the switch: a late
    // allocation inside the audio task is not acceptable. 4k frames is about
    // 256 ms of reference at 16 kHz.
    ref_buffer_.assign(kRefBufferFrames, 0);
    ESP_LOGI(TAG,
             "Dual-mic codec ready (mono ASR + stereo DOA, L/R on GPIO%d, left_gain=%.1f, "
             "playback_ref=%d)",
             (int)mic_din, left_gain_, input_reference_ ? 1 : 0);
}

DualMicAudioCodec::~DualMicAudioCodec() {
    doa_.Deinit();
    if (rx_handle_ != nullptr) {
        i2s_channel_disable(rx_handle_);
    }
    if (tx_handle_ != nullptr) {
        i2s_channel_disable(tx_handle_);
    }
}

int DualMicAudioCodec::Write(const int16_t* data, int samples) {
    std::vector<int32_t> buffer(samples);
    const int32_t volume_factor =
        (int32_t)(pow((double)output_volume_ / 100.0, 2) * 65536.0);
    for (int i = 0; i < samples; ++i) {
        const int64_t value = (int64_t)data[i] * volume_factor;
        buffer[i] = value > INT32_MAX ? INT32_MAX : (value < INT32_MIN ? INT32_MIN : (int32_t)value);
    }
    size_t bytes_written;
    ESP_ERROR_CHECK(i2s_channel_write(tx_handle_, buffer.data(), samples * sizeof(int32_t),
                                      &bytes_written, portMAX_DELAY));
    if (input_reference_) {
        StorePlaybackReference(data, samples);
    }
    // Anything already queued for the correlator came from before this write,
    // so the transition into playback is the moment to drop it.
    if (!doa_suppressing_) {
        doa_suppressing_ = true;
        doa_.InvalidateForPlayback();
    }
    if (doa_playback_frames_ < kPlaybackSuppressFrames) {
        doa_playback_frames_ = kPlaybackSuppressFrames;
    }
    return bytes_written / sizeof(int32_t);
}

void DualMicAudioCodec::StorePlaybackReference(const int16_t* data, int samples) {
    // The speaker runs at the output rate and the mics at the input rate; the
    // AFE wants the reference at the mic rate. Linear interpolation is enough:
    // the reference only has to let the echo canceller recognise what it just
    // played, it never reaches the listener.
    //
    // Positions are counted in OUTPUT-rate samples and are absolute, so the
    // resampling phase survives across Write() calls instead of restarting at
    // every frame, which would drift the reference away from the mic that
    // recorded the same playback.
    const double step = (double)output_sample_rate_ / (double)input_sample_rate_;
    for (int i = 0; i < samples; ++i) {
        const double interval_end = (double)(ref_in_count_ + 1);
        // Emit every output sample whose source position falls inside the
        // interval [ref_in_count_, interval_end), which is exactly the pair
        // (ref_last_, data[i]) available at this point.
        while (ref_out_pos_ < interval_end) {
            const double frac = ref_out_pos_ - (double)ref_in_count_;
            const double value = ref_last_ + (data[i] - ref_last_) * frac;
            ref_buffer_[ref_write_] = (int16_t)std::lround(value);
            ref_write_ = (ref_write_ + 1) % kRefBufferFrames;
            if (ref_read_ == ref_write_) {
                // Overflow: drop the oldest frame. The ring stays aligned by
                // draining from the read side, so no explicit reset is needed.
                ref_read_ = (ref_read_ + 1) % kRefBufferFrames;
            }
            ref_out_pos_ += step;
        }
        ref_last_ = data[i];
        ++ref_in_count_;
    }
}

int16_t DualMicAudioCodec::PopPlaybackReference() {
    if (ref_read_ != ref_write_) {
        int16_t value = ref_buffer_[ref_read_];
        ref_read_ = (ref_read_ + 1) % kRefBufferFrames;
        return value;
    }
    // The read side asks for more frames than the write side produced (the two
    // I2S clocks are independent), so hold the last level rather than feeding
    // the AEC a stream of zeros, which would look like a burst of dropouts.
    return ref_last_;
}

#if DUAL_MIC_LOG_RAW_DIAG
// Called from the 10 ms audio input task, so it stays a single cheap pass over
// the block and dumps at most one line per second.
//
// Measured with the two mics swapped between the same pair of slots: `mal` (the
// trailing byte, i.e. the eight clocks after the 24 data bits, where the
// INMP441 releases SD) and the +524288 rail both followed the microphone, not
// the slot, while `same` stayed 0 and the healthy microphone read `mal=0`. A
// healthy INMP441 leaves that trailing byte at 0x00 every frame; a non-zero
// count means the device driving that slot is releasing SD late or leaking.
// The frames printed below start two samples before the first railed one, so a
// single glitched frame can be told apart from a run.
void DualMicAudioCodec::ScanRawForDiagnostics(int frames) {
    constexpr int32_t kSaturation = 0x70000;  // ~88 % of 24-bit full scale
    int32_t peak_l = 0;
    int32_t peak_r = 0;
    int sat_l = 0;
    int sat_r = 0;
    int same = 0;
    int malformed_l = 0;
    int malformed_r = 0;
    int first_l = -1;
    int first_r = -1;
    for (int i = 0; i < frames; ++i) {
        const int32_t raw_l = read_buffer_[i * 2];
        const int32_t raw_r = read_buffer_[i * 2 + 1];
        const int32_t l = raw_l >> 12;
        const int32_t r = raw_r >> 12;
        const int32_t abs_l = l < 0 ? -l : l;
        const int32_t abs_r = r < 0 ? -r : r;
        if (abs_l > peak_l) {
            peak_l = abs_l;
        }
        if (abs_r > peak_r) {
            peak_r = abs_r;
        }
        if (abs_l > kSaturation) {
            ++sat_l;
            if (first_l < 0) {
                first_l = i;
            }
        }
        if (abs_r > kSaturation) {
            ++sat_r;
            if (first_r < 0) {
                first_r = i;
            }
        }
        if (raw_l == raw_r) {
            ++same;
        }
        if ((raw_l & 0xFF) != 0) {
            ++malformed_l;
        }
        if ((raw_r & 0xFF) != 0) {
            ++malformed_r;
        }
    }
    if (sat_l == 0 && sat_r == 0) {
        return;
    }
    const TickType_t now = xTaskGetTickCount();
    if (last_raw_diag_ticks_ != 0 && now - last_raw_diag_ticks_ < pdMS_TO_TICKS(1000)) {
        return;
    }
    last_raw_diag_ticks_ = now;

    char line[256];
    int n = snprintf(line, sizeof(line),
                     "raw sat L=%d R=%d at %d %d/%d mal L=%d R=%d peak L=%d R=%d same=%d |", sat_l,
                     sat_r, first_l, first_r, frames, malformed_l, malformed_r, (int)peak_l,
                     (int)peak_r, same);
    const int focus = first_l >= 0 ? first_l : first_r;
    int start = focus - 2;
    if (start < 0) {
        start = 0;
    }
    if (start > frames - 6) {
        start = frames > 6 ? frames - 6 : 0;
    }
    for (int i = start; i < frames && i < start + 6 && n < (int)sizeof(line) - 20; ++i) {
        n += snprintf(line + n, sizeof(line) - n, " %08x/%08x", (unsigned)read_buffer_[i * 2],
                      (unsigned)read_buffer_[i * 2 + 1]);
    }
    ESP_LOGW(TAG, "%s", line);
}
#endif

int DualMicAudioCodec::Read(int16_t* dest, int samples) {
    constexpr uint32_t kReadTimeoutMs = 200;
    if (dest == nullptr || samples <= 0 || samples > kMaxFrames) {
        return 0;
    }

    // The hardware I2S RX is always stereo. The upper layer asks for mono
    // frames, so read two slots per requested frame and keep the stereo pair
    // only for the DOA worker. With a playback reference the layout handed up
    // is interleaved [mic, reference] instead, so the request maps to half as
    // many mic frames.
    const int mic_frames = input_reference_ ? samples / 2 : samples;
    if (mic_frames <= 0 || mic_frames > kMaxFrames) {
        return 0;
    }
    const int read_slots = mic_frames * 2;
    size_t bytes_read;
    if (i2s_channel_read(rx_handle_, read_buffer_, read_slots * sizeof(int32_t), &bytes_read,
                         kReadTimeoutMs) != ESP_OK) {
        return 0;
    }

    const int got_slots = bytes_read / sizeof(int32_t);
    const int frames = got_slots / 2;
    if (discard_reads_ > 0) {
        // Mic settling transient right after i2s_channel_enable(), and the same
        // shape on the amplifier edge that EnableOutput() arms this for. Throw
        // the buffer away instead of handing it to the AFE or the DOA worker.
        --discard_reads_;
        return 0;
    }
#if DUAL_MIC_LOG_RAW_DIAG
    ScanRawForDiagnostics(frames);
#endif
    auto clamp_i16 = [](float value) -> int16_t {
        return value > INT16_MAX ? INT16_MAX : (value < -INT16_MAX ? -INT16_MAX : (int16_t)value);
    };

    for (int i = 0; i < frames; ++i) {
        // 24-bit INMP441 samples are left-aligned in the 32-bit slot; >> 12
        // keeps 20 significant bits, which is plenty for correlation and
        // leaves room for the left-channel calibration gain without clipping.
        const int32_t raw_left = read_buffer_[i * 2] >> 12;
        const int32_t raw_right = read_buffer_[i * 2 + 1] >> 12;
        // The DOA band-pass must stay on this local copy only. Feeding it back
        // into dest[] band-limits the ASR/wake-word signal as well, and the
        // wake word needs the full speech band: with the upper cut at 1.2 kHz
        // WakeNet stops firing outright.
        doa_buffer_[i * 2] =
            static_cast<int32_t>(doa_band_left_.Process(static_cast<float>(raw_left) * left_gain_));
        doa_buffer_[i * 2 + 1] =
            static_cast<int32_t>(doa_band_right_.Process(static_cast<float>(raw_right)));
        const int16_t mono =
#if DUAL_MIC_MONO_CHANNEL == 0
            clamp_i16(static_cast<float>(raw_left) * left_gain_);
#elif DUAL_MIC_MONO_CHANNEL == 1
            clamp_i16(static_cast<float>(raw_right));
#else
            clamp_i16(0.5f * (static_cast<float>(raw_left) + static_cast<float>(raw_right)));
#endif
        if (input_reference_) {
            dest[i * 2] = mono;
            dest[i * 2 + 1] = PopPlaybackReference();
        } else {
            dest[i] = mono;
        }
    }
    // See Write(): frames recorded while the amplifier is playing are the echo,
    // not the talker. Drop them instead of letting the correlator relock onto
    // its own speaker, and let the latch decay so a fresh utterance is accepted
    // again once the playback stops (a few tens of ms of tail after the last
    // frame is enough to cover the room decay).
    if (doa_playback_frames_ > 0) {
        doa_playback_frames_ -= frames;
        if (doa_playback_frames_ <= 0) {
            // The tail expired, so the next frame is real speech again and the
            // next transition into playback must invalidate the window anew.
            doa_suppressing_ = false;
        }
    } else {
        doa_.Feed(doa_buffer_, frames * 2);
    }
    return frames;
}

void DualMicAudioCodec::EnableInput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (enable == input_enabled_) {
        return;
    }
    if (enable) {
        ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));
        // Drop the first reads. INMP441 regulators settle over a few ms and the
        // shared clock lines are unstable until they do; the first frames read
        // back an enormous transient that reaches the AFE and stops the wake
        // word from firing. 5 reads (50 ms) measured too short, and so did 30
        // (300 ms): with the raw dump enabled, the block 70 ms after
        // i2s_channel_enable() still had 73 of 160 frames railed on one channel
        // (peak 489855 of 524287) with both channels pinned, and the block
        // 320 ms after it still read ac=17833 against a ~300 baseline. 50 reads
        // give the pair 500 ms.
        discard_reads_ = 50;
    } else {
        ESP_ERROR_CHECK(i2s_channel_disable(rx_handle_));
    }
    AudioCodec::EnableInput(enable);
}

void DualMicAudioCodec::EnableOutput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (enable == output_enabled_) {
        return;
    }
    if (enable) {
        ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
    } else {
        ESP_ERROR_CHECK(i2s_channel_disable(tx_handle_));
    }
    // The amp starts and stops with the device state, and each of those edges
    // couples into the mic pair over the shared ground: the speaker lines run
    // close to the mic header on the C board. Measured 2026-12-03 as a burst of
    // frames with one channel saturating against a near-silent partner
    // (rms=114730/281, rms=66951/297), confidence 0.02-0.06 and delay pinned at
    // +-6.06 samples. Those frames are not a bearing, they are the transient.
    //
    // Drop the same handful of reads EnableInput() drops, so the edge itself
    // never reaches the correlator. The burst is shorter than the 300 ms
    // playback suppression window, so this only has to cover the edge.
    if (enable) {
        discard_reads_ = 5;
    }
    AudioCodec::EnableOutput(enable);
}

void DualMicAudioCodec::SetVoiceActivity(bool active) {
    doa_.SetVoiceActive(active);
}
