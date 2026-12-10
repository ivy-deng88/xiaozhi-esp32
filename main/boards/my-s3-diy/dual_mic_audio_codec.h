#ifndef _MY_S3_DIY_DUAL_MIC_AUDIO_CODEC_H_
#define _MY_S3_DIY_DUAL_MIC_AUDIO_CODEC_H_

#include "audio_codec.h"

#include <driver/gpio.h>
#include <driver/i2s_std.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <vector>

// config.h enables this while chasing the intermittent left-channel burst; the
// header stays usable stand-alone by defaulting it off.
#ifndef DUAL_MIC_LOG_RAW_DIAG
#define DUAL_MIC_LOG_RAW_DIAG 0
#endif

// Logs the mono sample and echo reference actually handed to the AFE, once per
// second. This is what separates "the AFE is amplifying" from "the microphone
// really is this loud", and shows whether the reference level matches playback.
#ifndef DUAL_MIC_LOG_AFE_INPUT
#define DUAL_MIC_LOG_AFE_INPUT 1
#endif

// 2nd-order Butterworth biquad (RBJ cookbook) applied per channel to the DOA
// copy only, never to the mono ASR path.
struct DoaBiquad {
    void InitHighPass(float sample_rate, float cutoff_hz) {
        const float w0 = Omega(cutoff_hz, sample_rate);
        const float cos_w0 = cosf(w0);
        const float alpha = sinf(w0) / (2.0f * kButterworthQ);
        const float a0 = 1.0f + alpha;
        b0_ = (1.0f + cos_w0) * 0.5f / a0;
        b1_ = -(1.0f + cos_w0) / a0;
        b2_ = b0_;
        a1_ = -2.0f * cos_w0 / a0;
        a2_ = (1.0f - alpha) / a0;
    }

    void InitLowPass(float sample_rate, float cutoff_hz) {
        const float w0 = Omega(cutoff_hz, sample_rate);
        const float cos_w0 = cosf(w0);
        const float alpha = sinf(w0) / (2.0f * kButterworthQ);
        const float a0 = 1.0f + alpha;
        b0_ = (1.0f - cos_w0) * 0.5f / a0;
        b1_ = (1.0f - cos_w0) / a0;
        b2_ = b0_;
        a1_ = -2.0f * cos_w0 / a0;
        a2_ = (1.0f - alpha) / a0;
    }

    float Process(float x) {
        const float y = b0_ * x + b1_ * x1_ + b2_ * x2_ - a1_ * y1_ - a2_ * y2_;
        x2_ = x1_;
        x1_ = x;
        y2_ = y1_;
        y1_ = y;
        return y;
    }

private:
    static constexpr float kButterworthQ = 0.70710678f;
    static constexpr float kPi = 3.14159265f;

    static float Omega(float cutoff_hz, float sample_rate) {
        return 2.0f * kPi * cutoff_hz / sample_rate;
    }

    float b0_ = 1.0f, b1_ = 0.0f, b2_ = 0.0f, a1_ = 0.0f, a2_ = 0.0f;
    float x1_ = 0.0f, x2_ = 0.0f, y1_ = 0.0f, y2_ = 0.0f;
};

// Speech band-pass in front of the correlator. Two effects matter here:
//  - below ~900 Hz a room is one large coherent pressure field, so both mics
//    see essentially the same waveform and the correlation peak collapses into
//    a wide plateau around lag 0 (the "prom" values below 0.05 in the logs);
//    that plateau also biases the argmax toward 0, which is why endfire read
//    3.7 instead of 6.06 samples;
//  - above the spatial aliasing frequency c/(2d) two mirrored bearings
//    produce the same peak, so the delay no longer identifies a direction.
//  - above ~3.5 kHz only hiss and sibilance remain, which adds jitter.
// Keeping roughly 900 Hz - 3.5 kHz makes the peak narrow enough (about 5
// samples wide) that its position actually means a direction.
struct DoaBandPass {
    void Init(float sample_rate) {
        high_.InitHighPass(sample_rate, kHighPassHz);
        low_.InitLowPass(sample_rate, kLowPassHz);
    }

    float Process(float x) { return low_.Process(high_.Process(x)); }

private:
    // 500 Hz. Raising this to 900 Hz on 2026-12-08 was tried to stop the peak
    // being dragged toward lag 0 (an endfire talker read 3.70 samples instead
    // of 6.06) and made it clearly worse: the same talker then read 0.27,
    // i.e. straight ahead. Above 900 Hz the speech has too little energy and
    // too few coherent cycles in a 160 ms window, so the peak widens instead of
    // sharpening. The lag-0 pull has to be attacked elsewhere (see the
    // calibration gain in config.h), not by narrowing the band.
    static constexpr float kHighPassHz = 500.0f;
    // Do not narrow this on spatial-aliasing grounds. c/(2d) is 1319 Hz on the
    // 130 mm bar and 1715 Hz on the 100 mm one, but cutting the band to 1.2 kHz
    // was measured to be worse than the aliasing it removes: 160 ms then holds
    // too few coherent cycles, the peak turns into a wide plateau and the lag
    // runs away across a single utterance (delay swinging 1.8 <-> 6.0, i.e.
    // bearing 41 deg <-> 17 deg). The criterion that actually applies to
    // lag-axis cross-correlation is c/d (3430 Hz at 100 mm), because a sidelobe
    // only becomes a rival peak inside the search window once 1/f < d/c: the
    // shorter bar pushes that threshold UP, so 3.5 kHz is now almost free of
    // in-window rivals and there is even less reason to narrow it.
    // 3.5 kHz is the bandwidth DOA_BEARING_OFFSET_DEG was calibrated at.
    static constexpr float kLowPassHz = 3500.0f;

    DoaBiquad high_;
    DoaBiquad low_;
};

// Consumes interleaved L/R PCM frames, estimates the bearing with a
// normalised cross-correlation, and logs it at a low rate. The high-priority
// audio task only does a zero-wait queue send.
class DualMicDoaProcessor {
public:
    void Init(int sample_rate, int mic_distance_mm);
    void Deinit();
    void Feed(const int32_t* interleaved, int slots);
    void SetVoiceActive(bool active);
    /**
     * Declare that the frames about to arrive are playback echo, not speech.
     *
     * The windows fed during the suppression hold no talker, so the next real
     * utterance must not be compared against them: without this the first
     * Compute() of a fresh phrase mixes suppressed and live frames, and the
     * lock lands on whatever the mixture happens to correlate.
     *
     * Only the measurements are dropped; the locked target survives, so the
     * horn holds the seat it already found.
     */
    void InvalidateForPlayback();
    float GetLockedAngle() const { return locked_angle_.load(); }

private:
    static constexpr int kFramesPerFeed = 160;   // 10 ms @ 16 kHz
    // 160 ms of slack. Frames hold 32-bit samples (see below), so this queue is
    // already ~20 KB of internal RAM.
    static constexpr int kQueueLength = 16;
    // 160 ms @ 16 kHz. Twice the window collects ~3 dB more of the coherent
    // talker component, which matters because the bar only spans a few samples
    // at 16 kHz - 6.06 on the old 130 mm bar, 4.67 on the 100 mm one, where
    // 1 sample = 12.3 deg - so the correlation peak is easy to lose in room
    // noise. The 100 mm bar has less slack than this constant was tuned on;
    // 3200 (200 ms) is the next thing to try if `prom` reads low across the
    // board, at the cost of a slower first turn and more reverb in the window.
    static constexpr int kWindowFrames = 2560;
    static constexpr int kMaxLag = 16;
    // One block = this many accepted windows. 3, not 5.
    //
    // 5 made a block 200 ms, so the five-block median needed 25 accepted windows
    // (~1 s of good frames). A barge-in phrase is shorter than that: the
    // 2026-12-09 log shows a 1 s interruption producing a single block, so the
    // head never moved even though the reading had already flipped from +25 to
    // -9. With 3 windows a block is 120 ms and the same five-block decision
    // lands in ~600 ms - 40 % faster with the same outlier rejection, because
    // one bad block still has to be a bad 3-window median AND win 3 of 5.
    static constexpr int kAngleHistorySize = 3;

    // Blocks that must agree before the servo target moves. Five blocks of
    // kAngleHistorySize windows = 15 accepted windows = about 600 ms of speech,
    // so one short phrase cannot move the horn on its own: three new blocks are
    // needed to win a five-way median.
    //
    // The 2026-12-09 log is the reason. Within one phrase the delay is stable to
    // +-0.3 sample (+-4 deg), but between phrases it moves by 1-3 samples
    // (12-36 deg): the 100 mm bar's correlation main lobe is ~5.3 samples wide
    // (set by the 3 kHz passband) inside a +-4.67 sample search window, so its
    // flat top leaves the argmax free to land anywhere on it. Both readings pass
    // conf and prom, so no per-frame quality gate can tell them apart; only time
    // can.
    static constexpr int kLockMedianBlocks = 5;

    // 32-bit on purpose: the left channel is scaled up by DUAL_MIC_LEFT_GAIN and
    // a 16-bit intermediate would clip hard on loud speech, destroying the
    // inter-channel delay the bearing is computed from.
    struct Frame {
        int frames;
        int32_t left[kFramesPerFeed];
        int32_t right[kFramesPerFeed];
    };

    static void TaskEntry(void* arg);
    void Task();
    void Compute();
    /**
     * Feed one block's centre estimate (the median of the last
     * kAngleHistorySize accepted windows) into the servo target.
     *
     * Blocks are disjoint and arrive about every 120 ms of speech, so a phrase
     * gets several independent looks instead of one at its onset - the onset
     * block under-reads by 3-6 deg, which is what made a real 15 deg turn look
     * like 9.5 deg and hide inside the deadband.
     *
     * The decision uses the median of the last kLockMedianBlocks block medians,
     * so a single block that hopped to the wrong correlation lobe is outvoted
     * instead of swinging the horn. A real move still lands about 400 ms into
     * the first phrase, because two new blocks win the median of three.
     */
    void UpdateTargetLock(float median_angle);

    QueueHandle_t queue_ = nullptr;
    TaskHandle_t task_ = nullptr;

    int sample_rate_ = 16000;
    int mic_distance_mm_ = 90;
    int max_lag_ = 5;

    int32_t left_window_[kWindowFrames] = {0};
    int32_t right_window_[kWindowFrames] = {0};
    int window_count_ = 0;
    int process_counter_ = 0;
    TickType_t last_log_ticks_ = 0;
    TickType_t last_idle_log_ticks_ = 0;
    // (the old smoothed_angle_ IIR was removed: the log prints the per-window
    // value and the lock smooths over blocks, so nothing read it any more)
    uint32_t dropped_frames_ = 0;
    int valid_count_ = 0;

    // Sliding window of the last kAngleHistorySize accepted bearings. A block
    // is complete every time the write index wraps, which is when the lock gets
    // a fresh look (about every 200 ms of speech).
    float angle_history_[kAngleHistorySize] = {0};
    int angle_history_count_ = 0;
    int angle_history_index_ = 0;
    bool lock_initialized_ = false;
    // True once the current block has been fed to UpdateTargetLock. Without it
    // the same block would be evaluated on every 40 ms window.
    bool utterance_evaluated_ = false;
    // Ring of the last kLockMedianBlocks block medians. The decision uses their
    // median, so one block that hopped to the wrong correlation lobe cannot
    // swing the horn on its own.
    float block_median_[kLockMedianBlocks] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    int block_index_ = 0;
    int block_count_ = 0;
    std::atomic<float> locked_angle_{0.0f};
    float median_angle_ = 0.0f;  // median of the recent accepted angles (this utterance)

    std::atomic<bool> voice_active_{false};
    std::atomic<bool> reset_window_{false};
};

// Simplex codec: I2S0 drives MAX98357A, I2S1 reads two INMP441 microphones
// as a stereo pair on one SD line (L/R pins strapped to GND and 3V3).
// The upper layer still receives mono PCM (the proven ASR path); the stereo
// pair is kept internally only for DOA.
class DualMicAudioCodec : public AudioCodec {
public:
    DualMicAudioCodec(int input_sample_rate, int output_sample_rate, gpio_num_t spk_bclk,
                      gpio_num_t spk_ws, gpio_num_t spk_dout, gpio_num_t mic_sck,
                      gpio_num_t mic_ws, gpio_num_t mic_din, int mic_distance_mm,
                      float left_gain);
    ~DualMicAudioCodec() override;

    float GetLockedAngle() const { return doa_.GetLockedAngle(); }
    /**
     * True while the frames reaching the correlator are (or may still be) the
     * assistant's own playback.
     *
     * The pan task uses this on top of the device state: the state leaves
     * `speaking` as soon as the server stops sending TTS, but the TX DMA and the
     * room keep the speaker audible for another 200-400 ms, and the mics sit
     * 20 cm from it - measured 3-4x louder than the user. Without this gate the
     * head turns towards its own speaker after every reply.
     */
    bool IsPlaybackSuppressing() const { return doa_suppressing_.load(); }

protected:
    int Write(const int16_t* data, int samples) override;
    int Read(int16_t* dest, int samples) override;
    void EnableInput(bool enable) override;
    void EnableOutput(bool enable) override;
    void SetVoiceActivity(bool active) override;

private:
    void StorePlaybackReference(const int16_t* data, int samples, float gain);
    int16_t PopPlaybackReference();

    static constexpr int kMaxFrames = 512;
    static constexpr int kMaxSlots = kMaxFrames * 2;
    // Playback reference ring, used only when a software echo reference is
    // enabled. 24 kHz output is resampled into 16 kHz input frames, so the two
    // I2S clocks drift against each other and the ring is drained by the read
    // side instead of assuming a 1:1 write/read ratio.
    static constexpr int kRefBufferFrames = 4096;

    std::mutex data_if_mutex_;
    DualMicDoaProcessor doa_;
    float left_gain_ = 1.0f;
    // Frames of DOA to discard after the last playback write. Written by
    // Write() (output task) and consumed by Read() (input task).
    int doa_playback_frames_ = 0;
    // True while the latch above is held, so the entry into playback (the
    // transition, not each frame) triggers exactly one window invalidation.
    // Atomic: armed by Write() on the output task, cleared by Read() on the
    // input task, and polled by the servo task through IsPlaybackSuppressing().
    std::atomic<bool> doa_suppressing_{false};
    // Software playback reference for the AFE echo canceller. The board is
    // simplex in hardware (mic on I2S1, speaker on I2S0), so the reference is
    // whatever Write() just pushed to the speaker, resampled to the input rate.
    // ref_in_count_ counts output-rate samples already consumed and
    // ref_out_pos_ is the next source position to emit, both absolute, so the
    // resampling phase survives across Write() calls: 24 kHz -> 16 kHz is not
    // an integer ratio per frame.
    double ref_out_pos_ = 0.0;
    int64_t ref_in_count_ = 0;
    int ref_last_ = 0;
    // Fixed delay between "Write() returned" and "the speaker actually plays
    // it", in frames at the input rate (DUAL_MIC_REF_DELAY_MS). Empty when the
    // delay is configured to 0. A circular buffer of exactly that length, so
    // the sample leaving it is the one written one delay-length ago.
    std::vector<int16_t> ref_delay_;
    size_t ref_delay_pos_ = 0;
    std::vector<int16_t> ref_buffer_;
    int ref_write_ = 0;
    int ref_read_ = 0;
    // Set by EnableInput(). An INMP441 emits a large transient while its
    // internal regulator settles after the shared SCK/WS lines start, which
    // used to reach the AFE on the first frame after enable and break wake-up.
    int discard_reads_ = 0;
    int32_t read_buffer_[kMaxSlots] = {0};
    int32_t doa_buffer_[kMaxSlots] = {0};
    DoaBandPass doa_band_left_;
    DoaBandPass doa_band_right_;
    // DC / sub-bass blocker on the mono ASR path.
    //
    // The DOA copy has always gone through a 500 Hz high-pass, which is why its
    // logged rms sits around 180 in a quiet room. The mono path handed the raw
    // 20-bit sample straight to the AFE: the INMP441's DC offset and sub-bass
    // rumble survived, so `AFE voice out rms` read 1085~16082 with vad=1 while
    // nobody was speaking. That kept the uplink permanently open (encode queue
    // overflow), made the server VAD see speech during playback (cutting TTS
    // mid-sentence) and got the residue transcribed as user turns.
    //
    // 200 Hz keeps the whole speech band and the wake-word band intact (a
    // telephony-band 300 Hz high-pass is still fine for WakeNet) while removing
    // the 80-500 Hz rumble that the DOA band-pass was already filtering out.
    static constexpr float kMonoDcBlockHz = 200.0f;
    DoaBiquad mono_dc_block_;
#if DUAL_MIC_LOG_RAW_DIAG
    void ScanRawForDiagnostics(int frames);
    TickType_t last_raw_diag_ticks_ = 0;
#endif
};

#endif  // _MY_S3_DIY_DUAL_MIC_AUDIO_CODEC_H_
