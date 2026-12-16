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

// config.h normally defines this; the fallback keeps this file usable
// stand-alone, like the DUAL_MIC_LOG_* fallbacks in the header.
#ifndef DUAL_MIC_WAKE_CANDIDATE_ENABLED
#define DUAL_MIC_WAKE_CANDIDATE_ENABLED 0
#endif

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
// Write() arms this hold and Read() drains it, in MIC FRAMES, so the constant
// below is a wall-clock tail: Read() blocks on I2S and therefore drains the
// counter in real time at the input rate.
//
// Why 400 ms and not the old 1200 frames: the counter starts at the last
// Write(), but the speaker keeps playing after that - the TX DMA holds
// AUDIO_CODEC_DMA_DESC_NUM x AUDIO_CODEC_DMA_FRAME_NUM = 6 x 240 frames = 60 ms
// at 24 kHz, and the room adds another 200-400 ms of decay. The old value
// drained in roughly 75-150 ms of wall time, so the tail leaked through: the
// 2026-12-09 log shows accepted frames with rms 5996/8639 and conf 0.91 about
// 300 ms AFTER the state had already left `speaking`, i.e. the correlator was
// reading the assistant's own voice box (which sits 20 cm from the array and is
// 3-4x louder at the mics than the user) and the servo gate had already opened.
constexpr int kPlaybackSuppressMs = 400;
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

// Servo-facing target lock. Evidence arrives in ~120 ms blocks (see the
// history block in Compute()); blocks are collected per phrase and the
// decision is taken on the median of the last three PHRASE medians (see
// RecordLockBlock()/FinalizeLockPhrase()).
// 0.62: stricter than kMinConfidence, because a sample that only just qualifies
// still drags the target median. The 0.40..0.50 band is exactly where the bad
// readings cluster.
constexpr float kLockConfidence = 0.62f;
constexpr float kLockMaxRatio = 2.0f;
// 12 deg. The deadband has to cover the scatter of whole-phrase medians at a
// FIXED seat, which the 2026-12-16 conversation log puts at +-15 deg and
// worse (phrase medians -15 / +15 in consecutive utterances -- delay 0 vs
// +2 samples with the same talker in the same chair). The old 8 deg assumed
// block medians were independent evidence; inside one phrase they are not
// (same phoneme mix, same mouth orientation), so a biased phrase won the old
// five-block median and turned the horn once per utterance. 12 deg x the 1.6
// servo gain is still a coarse hop, which is why corroboration across
// phrases (below) does most of the work and the deadband only has to absorb
// the residual ring-median scatter.
constexpr float kLockDeadbandDeg = 12.0f;
// Two phrase medians are only averaged when they agree within this much;
// otherwise the newer phrase is treated as the outlier it usually is (or as
// the start of a real move that the third phrase will confirm).
constexpr float kPhraseAgreeDeg = 15.0f;
// A phrase closes after this long with no admitted block. Sentence pauses
// inside one utterance are usually shorter; turn gaps (TTS in between) are
// far longer. On a measurement reset (fresh VAD phrase / playback start) a
// shorter staleness already closes the phrase, so turn-final evidence is
// not thrown away when TTS starts quickly; fresher fragments are discarded
// instead of finalizing a VAD flap mid-phrase.
constexpr int kPhraseGapMs = 800;
constexpr int kPhraseResetMinGapMs = 400;
// Servo-move suppression, same shape as kPlaybackSuppressMs: the horn
// sweeps for a few hundred ms and its motor sits centimetres from the mics.
constexpr int kServoSuppressMs = 600;

// Wake-phrase candidate freshness. WakeNet fires roughly 100-300 ms after
// the last syllable of the wake phrase (AFE fetch latency), and the last
// accepted DOA window is computed during that syllable, so a candidate
// up to ~1 s old still describes the caller. 1.5 s leaves headroom for a
// slow phrase tail and AFE queueing, while anything older predates the
// wake phrase itself and would turn the horn to wherever the last idle
// noise came from.
constexpr int64_t kWakeCandidateMaxAgeUs = 1500 * 1000;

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
    // Print the two numbers the spacing sets, so a rebuild at a new distance can
    // be checked against the arithmetic instead of being trusted: max_delay is
    // the largest physically possible lag (the +-90 deg endfire limit) and
    // deg_per_lag is the raw quantisation of one integer lag at broadside.
    const float deg_per_lag =
        asinf(std::min(1.0f, 1.0f / std::max(max_delay, 1e-3f))) * kRadToDeg;
    ESP_LOGI(TAG,
             "DOA worker ready: rate=%d dist=%dmm max_lag=%d max_delay=%.2f samples (%.1f deg/lag)",
             sample_rate_, mic_distance_mm_, max_lag_, max_delay, deg_per_lag);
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
    const bool was_active = voice_active_.exchange(active);
    if (active && !was_active) {
        reset_window_.store(true);
        angle_history_count_ = 0;
        angle_history_index_ = 0;
        // Drop the previous utterance's centre estimate as well. Otherwise the
        // log shows the old median for the first few hundred ms of a new phrase,
        // which reads like a sudden jump to the previous seat and back.
        median_angle_ = 0.0f;
        // A new phrase is new evidence: let it be evaluated once.
        utterance_evaluated_ = false;
        // The previous target AND the phrase-median ring are deliberately
        // kept. Clearing them here would let one phrase's median decide the
        // horn alone, which is exactly the per-phrase 12-36 deg jump the
        // 2026-12-09 log shows; keeping the ring means a real move needs a
        // corroborating phrase before the horn turns.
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
    median_angle_ = 0.0f;
    utterance_evaluated_ = false;
    // Any pre-playback candidate is playback-era evidence now; drop it so a
    // wake detection during playback cannot promote a bearing measured
    // before the assistant started speaking.
    wake_candidate_valid_.store(false);
    // The phrase-median ring is deliberately NOT cleared here. It holds the
    // talker's position from before the reply, which is exactly the prior
    // the first phrase after the reply should be judged against; clearing
    // it let that one phrase's median decide the horn alone, and the
    // 2026-12-09 log shows phrase medians 12-36 deg apart at a fixed seat.
}

void DualMicDoaProcessor::DiscardQueuedMeasurements() {
    // Same measurement reset as a playback invalidation, but only the atomic
    // parts: the pan task arms this right after a servo move, and writing
    // the DOA task's rings from that task would race it. The reset consumer
    // in Task() does the rest (including closing a stale running phrase so
    // its evidence is kept, then dropping fresher fragments).
    reset_window_.store(true);
    wake_candidate_valid_.store(false);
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
            // Close the running lock phrase first if it has gone stale (a
            // turn just ended or playback is starting): its evidence is
            // complete by now. A fresher fragment is a VAD flap mid-phrase;
            // discarding it keeps one phrase from voting twice.
            if (phrase_block_count_ > 0) {
                if (xTaskGetTickCount() - last_phrase_block_tick_ >=
                    pdMS_TO_TICKS(kPhraseResetMinGapMs)) {
                    FinalizeLockPhrase();
                } else {
                    phrase_block_count_ = 0;
                    phrase_block_index_ = 0;
                }
            }
            window_count_ = 0;
            process_counter_ = 0;
            valid_count_ = 0;
            // A fresh utterance / playback invalidation also drops the wake
            // candidate and its block ring: both were measured before this
            // reset and must not be promoted by a later wake detection.
            wake_block_count_ = 0;
            wake_block_index_ = 0;
            wake_candidate_valid_.store(false);
        }
        if (wake_promote_pending_.exchange(false)) {
            // locked_angle_ already holds the promoted candidate (published
            // synchronously from the AFE task). Seed the phrase ring with it
            // as phrase #0 and start a fresh running phrase, so post-wake
            // speech is corroborated against the wake seat: the first real
            // phrase can only confirm or (with a second agreeing phrase)
            // correct it, never move the horn on its own.
            memset(phrase_median_, 0, sizeof(phrase_median_));
            phrase_median_[0] = wake_candidate_angle_.load();
            phrase_median_count_ = 1;
            phrase_median_index_ = 1;
            phrase_block_count_ = 0;
            phrase_block_index_ = 0;
            lock_initialized_.store(true);
        }
        if (phrase_block_count_ > 0 && xTaskGetTickCount() - last_phrase_block_tick_ >=
                                        pdMS_TO_TICKS(kPhraseGapMs)) {
            FinalizeLockPhrase();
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
#if !DUAL_MIC_WAKE_CANDIDATE_ENABLED
            // Keep draining the queue, but never compute DOA outside speech.
            continue;
#else
            // Wake-candidate mode: fall through and accumulate/correlate
            // during the wake phrase too. Compute() leaves locked_angle_
            // alone while VAD is inactive (see UpdateTargetLock) and only
            // maintains the candidate that PromoteWakeCandidate() publishes
            // if WakeNet fires while it is fresh.
#endif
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
    // No voice_active term: with the wake candidate enabled Compute() also
    // runs in idle, where conf/prom/rms/ratio/range are the speech gate;
    // with it disabled Task() never calls Compute() outside VAD speech.
    const bool sample_valid = range_ok && conf_ok && level_ok && ratio_ok && peak_ok;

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

    // Always compute this window's own bearing, accepted or not, so the log's
    // `raw` column means what the README says it means. It used to be left at
    // smoothed_angle_ for rejected windows, which made the suppressed lines
    // self-contradictory (e.g. delay=1.31 next to raw=-9.7: the delay says +6
    // deg, the stale smoothed value said -9.7) and sent more than one debugging
    // session down the wrong path.
    const float sin_theta = usable_delay / max_delay_samples;
    const float instant_angle = ToBearingFrame(asinf(sin_theta) * kRadToDeg);
    if (accepted) {
        // A phrase is sampled in blocks of kAngleHistorySize accepted windows
        // (~120 ms), and each completed block is evaluated once.
        //
        // It used to freeze on the FIRST block and never look again. The
        // 2026-12-09 log shows why that is wrong: the onset block reads 3-6 deg
        // closer to 0 than the rest of the same phrase (the correlation peak
        // needs a few windows to settle onto the true lag), so the lock was
        // built from the least accurate part of every phrase. Concretely, a
        // talker who turned by ~15 deg produced med=-20.3 on the first phrase
        // (only 9.5 deg from the lock, i.e. inside the deadband, no move) and
        // -29.7 on the second, and the head only turned on the second phrase.
        // Re-arming the evaluation every block gives a phrase a fresh,
        // independent look instead of one look at its worst moment.
        if (confidence > kLockConfidence && rms_ratio < kLockMaxRatio) {
            angle_history_[angle_history_index_] = instant_angle;
            angle_history_index_ = (angle_history_index_ + 1) % kAngleHistorySize;
            if (angle_history_count_ < kAngleHistorySize) {
                ++angle_history_count_;
            } else if (angle_history_index_ == 0) {
                // Only when the block has been completely replaced, i.e. every
                // kAngleHistorySize accepted windows. Re-arming on every window
                // would evaluate a window that still holds four samples of the
                // previous block, so two consecutive evaluations would agree by
                // construction and the confirmation would mean nothing again.
                utterance_evaluated_ = false;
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
    // outliers; a deadband plus a per-phrase confirmation keep a future servo
    // from chasing reflections. Invalid windows simply hold the previous
    // target.
    if (angle_history_count_ == kAngleHistorySize) {
        float median_samples[kAngleHistorySize];
        memcpy(median_samples, angle_history_, sizeof(median_samples));
        std::nth_element(median_samples, median_samples + kAngleHistorySize / 2,
                         median_samples + kAngleHistorySize);
        UpdateTargetLock(median_samples[kAngleHistorySize / 2]);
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
                 locked, median_angle_, instant_angle, usable_delay, confidence,
                 confidence - rival, rms_ratio,
                 mic_distance_mm_);
    } else {
#if DUAL_MIC_WAKE_CANDIDATE_ENABLED
        if (!voice_active_.load()) {
            // Idle silence now reaches Compute() (wake-candidate mode):
            // rejected windows are the normal state, not a fault, and
            // logging them would spam two lines a second forever. Accepted
            // windows above still log, so a candidate forming during a
            // wake phrase stays visible in the monitor.
            return;
        }
#endif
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
                 reason, locked, median_angle_, instant_angle, usable_delay, confidence,
                 confidence - rival, rms_l, rms_r, rms_ratio, mic_distance_mm_);
    }
}

void DualMicDoaProcessor::UpdateTargetLock(float median_angle) {
    // ---- evidence: once per completed block of windows ----
    // Compute() calls this on every 40 ms window, but only a completed block is
    // worth acting on: two consecutive calls would read the same median and the
    // "two confirmations" would confirm nothing (that was the bug that made the
    // old kLockConfirmRuns useless). utterance_evaluated_ is cleared when the
    // history block wraps, i.e. every kAngleHistorySize accepted windows.
    if (utterance_evaluated_) {
        return;
    }
    utterance_evaluated_ = true;

#if DUAL_MIC_WAKE_CANDIDATE_ENABLED
    if (!voice_active_.load()) {
        // Idle (wake-word) path: maintain only the wake candidate. The
        // locked target and its phrase ring stay untouched, so ambient
        // sound cannot move the horn; PromoteWakeCandidate() publishes
        // this candidate if WakeNet fires while it is still fresh.
        UpdateWakeCandidate(median_angle);
        return;
    }
#endif

    RecordLockBlock(median_angle);
}

float DualMicDoaProcessor::PhraseBlockMedian() const {
    // Valid entries are the first phrase_block_count_ slots until the ring
    // wraps, after which all slots hold real blocks. Median over the valid
    // entries only: the previous lock ring read its still-empty slots as
    // 0.0 deg, which biased early evidence toward bearing 0 (visible in the
    // 2026-12-16 log as a spurious correction right after wake reseeding).
    const int n = phrase_block_count_;
    float sorted[kPhraseBlockRing];
    const int valid = std::min(n, kPhraseBlockRing);
    memcpy(sorted, phrase_block_median_, valid * sizeof(float));
    std::sort(sorted, sorted + valid);
    return sorted[valid / 2];
}

void DualMicDoaProcessor::RecordLockBlock(float block_median) {
    phrase_block_median_[phrase_block_index_] = block_median;
    phrase_block_index_ = (phrase_block_index_ + 1) % kPhraseBlockRing;
    if (phrase_block_count_ < kPhraseBlockRing) {
        ++phrase_block_count_;
    }
    last_phrase_block_tick_ = xTaskGetTickCount();

    if (!lock_initialized_.load() && phrase_block_count_ >= 3) {
        // Boot / button start with no wake promotion: lock onto the first
        // phrase quickly (three blocks ~360 ms), as the old first-block
        // shortcut did, instead of waiting for the phrase to close. The
        // closing median still corroborates from the next phrase on.
        locked_angle_.store(PhraseBlockMedian());
        lock_initialized_.store(true);
    }
}

void DualMicDoaProcessor::FinalizeLockPhrase() {
    if (phrase_block_count_ == 0) {
        return;
    }
    const float phrase = PhraseBlockMedian();
    phrase_median_[phrase_median_index_] = phrase;
    phrase_median_index_ = (phrase_median_index_ + 1) % kPhraseMedianRing;
    if (phrase_median_count_ < kPhraseMedianRing) {
        ++phrase_median_count_;
    }
    phrase_block_count_ = 0;
    phrase_block_index_ = 0;

    if (!lock_initialized_.load()) {
        // A lone short first phrase (the quick-lock above needs 3 blocks):
        // pointing at it beats staying parked at bearing 0.
        locked_angle_.store(phrase);
        lock_initialized_.store(true);
        return;
    }

    float evidence = 0.0f;
    if (phrase_median_count_ == 1) {
        // Only one corroborating median exists (the wake seed, or the first
        // phrase after boot): it IS the current target by construction, so
        // this cannot move the horn -- it just confirms the seat.
        evidence = phrase_median_[0];
    } else if (phrase_median_count_ == 2) {
        // Two phrases: their mean is the evidence only if they agree.
        // Disagreement means one of them is the biased outlier (or a real
        // move just started); holding is correct either way until the
        // third phrase decides.
        if (fabsf(phrase_median_[0] - phrase_median_[1]) > kPhraseAgreeDeg) {
            return;
        }
        evidence = 0.5f * (phrase_median_[0] + phrase_median_[1]);
    } else {
        float sorted[kPhraseMedianRing];
        memcpy(sorted, phrase_median_, sizeof(sorted));
        std::sort(sorted, sorted + kPhraseMedianRing);
        evidence = sorted[kPhraseMedianRing / 2];
    }

    const float current = locked_angle_.load();
    if (fabsf(evidence - current) < kLockDeadbandDeg) {
        return;
    }
    // Land exactly on the evidence. A partial step (the old 0.8 x delta) left
    // 3.7-6.7 deg behind, which the deadband then froze in place.
    locked_angle_.store(evidence);
}

#if DUAL_MIC_WAKE_CANDIDATE_ENABLED
void DualMicDoaProcessor::UpdateWakeCandidate(float block_median) {
    wake_block_median_[wake_block_index_] = block_median;
    wake_block_index_ = (wake_block_index_ + 1) % kWakeCandidateBlocks;
    if (wake_block_count_ < kWakeCandidateBlocks) {
        ++wake_block_count_;
    }
    if (wake_block_count_ < kWakeCandidateBlocks) {
        // One or two blocks are not a bearing yet: a single block can still
        // be the wrong correlation lobe (see UpdateTargetLock). The wake
        // phrase is long enough to fill the ring; if it is not, promotion
        // simply does not happen and the normal VAD lock takes over.
        return;
    }
    float sorted[kWakeCandidateBlocks];
    memcpy(sorted, wake_block_median_, sizeof(sorted));
    std::sort(sorted, sorted + kWakeCandidateBlocks);
    wake_candidate_angle_.store(sorted[kWakeCandidateBlocks / 2]);
    wake_candidate_time_us_.store(esp_timer_get_time());
    wake_candidate_valid_.store(true);
}

bool DualMicDoaProcessor::PromoteWakeCandidate() {
    const float held = locked_angle_.load();
    if (!wake_candidate_valid_.load()) {
        ESP_LOGI(TAG, "Wake DOA: no candidate from the wake phrase, holding bearing=%.1f",
                 held);
        return false;
    }
    const int64_t age_us = esp_timer_get_time() - wake_candidate_time_us_.load();
    if (age_us < 0 || age_us > kWakeCandidateMaxAgeUs) {
        ESP_LOGI(TAG, "Wake DOA: candidate stale (age=%.0f ms), holding bearing=%.1f",
                 age_us / 1000.0, held);
        return false;
    }
    const float candidate = wake_candidate_angle_.load();
    // Publish synchronously: the DOA task may be parked on its queue during
    // the connecting state (no frames are read then), while the pan task
    // polls locked_angle_ every 100 ms and should turn immediately.
    locked_angle_.store(candidate);
    lock_initialized_.store(true);
    // The phrase ring is seeded from this seat on the next DOA task
    // iteration (see wake_promote_pending_ consumption in Task()).
    wake_promote_pending_.store(true);
    ESP_LOGI(TAG, "Wake DOA: bearing=%.1f (candidate age %.0f ms), servo target updated",
             candidate, age_us / 1000.0);
    return true;
}
#else
bool DualMicDoaProcessor::PromoteWakeCandidate() {
    return false;
}
#endif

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
    // Delay line in front of the reference ring; see DUAL_MIC_REF_DELAY_MS.
    // Zero-filled, so a playback session starts with that much silence, which
    // is exactly the DMA latency the speaker is still working through.
    if (input_reference_ && DUAL_MIC_REF_DELAY_MS > 0) {
        const size_t delay_frames =
            (size_t)input_sample_rate_ * (size_t)DUAL_MIC_REF_DELAY_MS / 1000;
        ref_delay_.assign(delay_frames, 0);
    }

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
    mono_dc_block_.InitHighPass(static_cast<float>(input_sample_rate_), kMonoDcBlockHz);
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
#if DUAL_MIC_LOG_TX_LEVEL
    // Diagnostic for "text on screen but the speaker is silent": it separates
    // the three cases that look identical from the outside.
    //   no TX line at all  -> nothing reaches the codec (decode/queue/state)
    //   TX line, peak=0    -> real frames but all zero: volume 0 or a silent
    //                         source, the amp is innocent
    //   TX line, peak large-> the I2S stream is fine, look at the amp / wiring
    // One line per second, so a whole reply costs a handful of lines.
    {
        static TickType_t last_tx_log = 0;
        const TickType_t now_ticks = xTaskGetTickCount();
        if (now_ticks - last_tx_log >= pdMS_TO_TICKS(1000)) {
            last_tx_log = now_ticks;
            int32_t peak = 0;
            for (int i = 0; i < samples; ++i) {
                const int32_t magnitude = buffer[i] < 0 ? -buffer[i] : buffer[i];
                if (magnitude > peak) {
                    peak = magnitude;
                }
            }
            // "of" is the full scale AT THIS VOLUME (volume_factor x 32767), so
            // peak/of reads directly as a percentage: 90 % is a healthy stream,
            // a few percent means the amp gets almost nothing, 0 means silence.
            ESP_LOGI(TAG, "TX %d samples, vol=%d, peak=%ld (of %ld)", samples, output_volume_,
                     (long)peak, (long)((int64_t)volume_factor * 32767));
        }
    }
#endif
    if (input_reference_) {
        // The reference must be what the speaker actually plays, not the raw
        // decode output: the amp is driven with data * volume_factor, so at
        // volume 50 the played signal is 0.25x of `data` while the reference
        // used to be the full-scale `data`. That 4x mismatch makes the adaptive
        // echo canceller over-subtract and leaves a large residue, which is what
        // pushed `AFE voice out rms` above the microphone level during
        // playback. At volume 100 the factor is 1.0 and the two matched, which
        // is why the problem looked volume dependent.
        const float ref_gain =
            static_cast<float>(volume_factor) / 65536.0f;
        StorePlaybackReference(data, samples, ref_gain);
    }
    // Anything already queued for the correlator came from before this write,
    // so the transition into playback is the moment to drop it.
    if (!doa_suppressing_.load()) {
        doa_suppressing_.store(true);
        doa_.InvalidateForPlayback();
    }
    // Convert the wall-clock tail into mic frames: Read() blocks on I2S, so the
    // counter drains in real time at the input rate.
    const int suppress_frames = input_sample_rate_ * kPlaybackSuppressMs / 1000;
    if (doa_playback_frames_ < suppress_frames) {
        doa_playback_frames_ = suppress_frames;
    }
    return bytes_written / sizeof(int32_t);
}

void DualMicAudioCodec::StorePlaybackReference(const int16_t* data, int samples, float gain) {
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
        // Emit the reference samples that belong to the playback position of
        // data[i]. The source pair actually available at this point is
        // (ref_last_ = data[i-1] at position ref_in_count_-1, data[i] at
        // position ref_in_count_), so the resampler must resolve the source
        // interval [ref_in_count_-1, ref_in_count_).
        //
        // The old `ref_in_count_ + 1` here was off by one source sample: the
        // k-th emitted reference then held playback[k*step - 1] instead of
        // playback[k*step], i.e. it LED the playback by one output sample at
        // every point in the stream (41.7 us at 24 kHz, 0.67 input samples).
        // A lead is worse than a lag for an adaptive echo canceller: the
        // filter converges onto the position of maximum correlation, so a
        // consistently slipped reference leaves a misalignment error it cannot
        // average away, and the leftover is exactly the "AFE output louder
        // than the microphone" residue seen during TTS. Verified with the same
        // resampler driven by a ramp: shipped mean_err 0.99 / max_err 1.00
        // output samples, corrected 0.00.
        const double interval_end = (double)ref_in_count_;
        // Emit every output sample whose source position falls inside the
        // interval ending here, which is exactly the pair (ref_last_, data[i])
        // available at this point.
        while (ref_out_pos_ < interval_end) {
            const double frac = ref_out_pos_ - (double)(ref_in_count_ - 1);
            double value = ref_last_ + (data[i] - ref_last_) * frac;
            value *= gain;
            if (!ref_delay_.empty()) {
                // Kept for other DMA geometries. my-s3-diy uses 0: the
                // reference is stored after i2s_channel_write() has queued the
                // whole chunk, so its first sample is about to play now. A
                // 60 ms delay here fed the AEC the previous chunk while the
                // mic heard the current one, leaving `AFE voice out rms` at
                // 9000-19000 during TTS.
                const size_t size = ref_delay_.size();
                ref_delay_[ref_delay_pos_] = (int16_t)std::lround(value);
                ref_delay_pos_ = (ref_delay_pos_ + 1) % size;
                value = ref_delay_[ref_delay_pos_];  // size frames old
            }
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
    // The ring is empty: either the speaker is silent, or the two I2S clocks
    // drifted and this frame has no reference yet.
    //
    // This MUST be silence. Holding ref_last_ here feeds the adaptive echo
    // canceller a constant DC level that has no counterpart in the mic signal,
    // so the filter diverges and the AFE output fills with large-amplitude
    // garbage: measured `AFE voice out rms` 1000~16082 with vad=1 for ten
    // seconds while nobody was speaking. That kept the uplink permanently open,
    // overflowed the encode queue and got the assistant's own voice
    // transcribed as user turns.
    return 0;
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
        // Strip DC / sub-bass before the AFE. Without this the INMP441 offset
        // reaches the echo canceller at full 20-bit scale, which is what kept
        // `AFE voice out rms` at 1085~16082 with vad=1 in a silent room.
        const int16_t mono_clean = clamp_i16(mono_dc_block_.Process(static_cast<float>(mono)));
        if (input_reference_) {
            dest[i * 2] = mono_clean;
            dest[i * 2 + 1] = PopPlaybackReference();
        } else {
            dest[i] = mono_clean;
        }

#if DUAL_MIC_LOG_AFE_INPUT
        // Decisive diagnostic for "is the AFE amplifying, or is the mic really
        // this loud": logs the exact mono sample handed to the AFE together with
        // the echo reference it is paired with. One line per second.
        {
            static TickType_t last_log = 0;
            const TickType_t now = xTaskGetTickCount();
            if (now - last_log >= pdMS_TO_TICKS(1000)) {
                last_log = now;
                double mono_sum = 0.0;
                double ref_sum = 0.0;
                const int frames_for_log = frames;
                for (int k = 0; k < frames_for_log; ++k) {
                    const double m = dest[k * 2];
                    const double r = dest[k * 2 + 1];
                    mono_sum += m * m;
                    ref_sum += r * r;
                }
                const double n = frames_for_log > 0 ? frames_for_log : 1;
                ESP_LOGI(TAG, "AFE input: mono rms=%.0f ref rms=%.0f",
                         sqrt(mono_sum / n), sqrt(ref_sum / n));
            }
        }
#endif
    }
    // See Write(): frames recorded while the amplifier is playing are the echo,
    // not the talker. Drop them instead of letting the correlator relock onto
    // its own speaker, and let the latch decay so a fresh utterance is accepted
    // again once the playback stops. The hold covers the TX DMA (6 x 240 frames
    // = 60 ms at 24 kHz) plus the room decay; see kPlaybackSuppressMs.
    // The servo latch is the same shape: frames recorded while the pan motor
    // sweeps are dropped so the correlator cannot lock onto the horn itself.
    if (doa_servo_suppress_frames_ > 0) {
        doa_servo_suppress_frames_ = std::max(0, doa_servo_suppress_frames_ - frames);
    }
    if (doa_playback_frames_ > 0) {
        doa_playback_frames_ -= frames;
        if (doa_playback_frames_ <= 0) {
            // The tail expired, so the next frame is real speech again and the
            // next transition into playback must invalidate the window anew.
            doa_suppressing_.store(false);
        }
    } else if (doa_servo_suppress_frames_ <= 0) {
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
        // Start the reference delay line from silence: it must not carry the
        // tail of the previous playback, which would be 60 ms of audio the
        // canceller tries to subtract from a silent speaker.
        std::fill(ref_delay_.begin(), ref_delay_.end(), (int16_t)0);
        ref_delay_pos_ = 0;
    } else {
        // Playback stopped: drop every queued reference frame and the
        // resampling state, so the canceller never tries to subtract audio the
        // speaker has already finished playing.
        ref_read_ = ref_write_;
        ref_last_ = 0;
    }
    AudioCodec::EnableOutput(enable);
}

void DualMicAudioCodec::SetVoiceActivity(bool active) {
    doa_.SetVoiceActive(active);
}

void DualMicAudioCodec::SuppressDoaAfterServoMove() {
    doa_servo_suppress_frames_ = input_sample_rate_ * kServoSuppressMs / 1000;
    doa_.DiscardQueuedMeasurements();
}

void DualMicAudioCodec::OnWakeWordDetected(const std::string& wake_word) {
    if (doa_.PromoteWakeCandidate()) {
        ESP_LOGI(TAG, "Wake word '%s': pan servo turns to the caller", wake_word.c_str());
    } else {
        ESP_LOGI(TAG, "Wake word '%s': no fresh DOA candidate, servo holds bearing=%.1f",
                 wake_word.c_str(), GetLockedAngle());
    }
}
