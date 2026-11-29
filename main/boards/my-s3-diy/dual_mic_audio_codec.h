#ifndef _MY_S3_DIY_DUAL_MIC_AUDIO_CODEC_H_
#define _MY_S3_DIY_DUAL_MIC_AUDIO_CODEC_H_

#include "audio_codec.h"

#include <driver/gpio.h>
#include <driver/i2s_std.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <atomic>
#include <mutex>

// Consumes interleaved L/R PCM frames, estimates the bearing with a
// normalised cross-correlation, and logs it at a low rate. The high-priority
// audio task only does a zero-wait queue send.
class DualMicDoaProcessor {
public:
    void Init(int sample_rate, int mic_distance_mm);
    void Deinit();
    void Feed(const int16_t* interleaved, int slots);
    void SetVoiceActive(bool active);
    float GetLockedAngle() const { return locked_angle_.load(); }

private:
    static constexpr int kFramesPerFeed = 160;   // 10 ms @ 16 kHz
    static constexpr int kQueueLength = 32;
    static constexpr int kWindowFrames = 1280;  // 80 ms @ 16 kHz
    static constexpr int kMaxLag = 16;
    static constexpr int kAngleHistorySize = 7;

    struct Frame {
        int frames;
        int16_t left[kFramesPerFeed];
        int16_t right[kFramesPerFeed];
    };

    static void TaskEntry(void* arg);
    void Task();
    void Compute();

    QueueHandle_t queue_ = nullptr;
    TaskHandle_t task_ = nullptr;

    int sample_rate_ = 16000;
    int mic_distance_mm_ = 90;
    int max_lag_ = 5;

    int16_t left_window_[kWindowFrames] = {0};
    int16_t right_window_[kWindowFrames] = {0};
    int window_count_ = 0;
    int process_counter_ = 0;
    TickType_t last_log_ticks_ = 0;
    float smoothed_angle_ = 0.0f;
    uint32_t dropped_frames_ = 0;
    int valid_count_ = 0;

    float angle_history_[kAngleHistorySize] = {0};
    int angle_history_count_ = 0;
    int angle_history_index_ = 0;
    TickType_t last_lock_ticks_ = 0;
    bool lock_initialized_ = false;
    std::atomic<float> locked_angle_{0.0f};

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

protected:
    int Write(const int16_t* data, int samples) override;
    int Read(int16_t* dest, int samples) override;
    void EnableInput(bool enable) override;
    void EnableOutput(bool enable) override;
    void SetVoiceActivity(bool active) override;

private:
    static constexpr int kMaxFrames = 512;
    static constexpr int kMaxSlots = kMaxFrames * 2;

    std::mutex data_if_mutex_;
    DualMicDoaProcessor doa_;
    float left_gain_ = 1.0f;
    int32_t read_buffer_[kMaxSlots] = {0};
    int16_t doa_buffer_[kMaxSlots] = {0};
};

#endif  // _MY_S3_DIY_DUAL_MIC_AUDIO_CODEC_H_
