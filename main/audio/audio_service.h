#ifndef AUDIO_SERVICE_H
#define AUDIO_SERVICE_H

#include <atomic>
#include <deque>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <model_path.h>
#include "esp_ae_rate_cvt.h"
#include "esp_audio_enc.h"
#include "esp_audio_types.h"
#include "esp_opus_dec.h"
#include "esp_opus_enc.h"

#include "audio_codec.h"
#include "audio_debugger.h"
#include "audio_engine.h"
#include "fixed_queue.h"
#include "ogg_demuxer.h"
#include "protocol.h"

/*
 * There are two types of audio data flow:
 * 1. (MIC) -> [Audio Engine] -> {Encode Queue} -> [Opus Encoder] -> {Send Queue} -> (Server)
 * 2. (Server) -> {Decode Queue} -> [Opus Decoder] -> {Playback Queue} -> (Speaker)
 *
 * We use dedicated tasks for input, output, and Opus encoding/decoding.
 *
 * Decode Queue and Send Queue are the main queues, because Opus packets are quite smaller than PCM
 * packets.
 *
 */

#define OPUS_FRAME_DURATION_MS 60
// Uplink frames waiting for the Opus encoder. The encoder task sits below the
// AFE task in priority, so a burst of gated frames during playback can back up;
// 2 frames (120 ms) overflowed almost immediately. 8 frames is 480 ms of
// headroom for ~15 KB of PCM.
#define MAX_ENCODE_TASKS_IN_QUEUE 8
#define MAX_PLAYBACK_TASKS_IN_QUEUE 2
// 3000 ms of decoded-ahead audio. The server sends ~1500ms ahead of the
// playback position; with the old 1200ms cap a catch-up burst after a
// sender stall overflowed the queue and packets were silently dropped,
// and even 1800ms let clustered WiFi/TCP delivery delays (measured
// output gaps up to 2.3s with an empty queue) drain the buffer dry.
#define MAX_DECODE_PACKETS_IN_QUEUE (3000 / OPUS_FRAME_DURATION_MS)
#define MAX_SEND_PACKETS_IN_QUEUE (2400 / OPUS_FRAME_DURATION_MS)
#define AUDIO_TESTING_MAX_DURATION_MS 10000
// Minimum AFE output level, while the assistant is speaking, for a frame to be
// uploaded. Measured on this board with the echo reference correctly scaled:
// residue during playback sits at 100~1460, a real user utterance at 11383.
// Raise it if the assistant still interrupts itself, lower it if a quiet
// barge-in is ignored.
#define UPLINK_MIN_RMS_DURING_PLAYBACK 1500
// Consecutive over-gate frames required before any of them is uploaded, while
// the assistant is speaking. The level gate alone cannot separate a residue
// burst from a real interruption on this board: after a near-end utterance the
// adaptive canceller rings for a few frames and the 2026-12-11 log shows
// peak_rms of 12000~23000 arriving on mono rms of 6~1500, i.e. the frame is
// mostly canceller overshoot rather than speech. Those bursts are short (1-10
// frames of 32) while a spoken "等一下停" is far longer, so persistence is the
// discriminator. 5 frames is 300 ms of continuous speech; a transient that
// survives 300 ms is not a transient.
// Raise it if overshoot still gates itself through, lower it if a short
// barge-in word ("停") starts being dropped.
#define UPLINK_GATE_MIN_CONSECUTIVE_FRAMES 5
// Frames held back while the persistence run is still building. Same order as
// UPLINK_GATE_MIN_CONSECUTIVE_FRAMES, so the frames buffered while a real
// utterance ramps up are exactly the ones that get flushed once it opens the
// gate. One more frame than the run requirement keeps the loud frame that
// completes the run inside the flush.
#define kUplinkHoldFrames (UPLINK_GATE_MIN_CONSECUTIVE_FRAMES + 1)
// Frames below this level are replaced with digital silence before upload.
// Frames below this level are replaced with digital silence before upload.
// Only a floor against the empty-room noise: barge-in is decided from the
// stop-word whitelist on the server, so this must stay low enough to keep a
// quietly spoken "停" audible. Real utterances measure 2000+ on this scale.
#define UPLINK_SILENCE_FLOOR_RMS 600
#define MAX_TIMESTAMPS_IN_QUEUE 3

#define AUDIO_POWER_TIMEOUT_MS 15000
#define AUDIO_POWER_CHECK_INTERVAL_MS 1000

#define AS_EVENT_AUDIO_TESTING_RUNNING (1 << 0)
#define AS_EVENT_WAKE_WORD_RUNNING (1 << 1)
#define AS_EVENT_AUDIO_PROCESSOR_RUNNING (1 << 2)
#define AS_EVENT_AUDIO_INPUT_STOP_REQUEST (1 << 4)

#define AS_OPUS_GET_FRAME_DRU_ENUM(duration_ms)                  \
    ((duration_ms) == 5     ? ESP_OPUS_ENC_FRAME_DURATION_5_MS   \
     : (duration_ms) == 10  ? ESP_OPUS_ENC_FRAME_DURATION_10_MS  \
     : (duration_ms) == 20  ? ESP_OPUS_ENC_FRAME_DURATION_20_MS  \
     : (duration_ms) == 40  ? ESP_OPUS_ENC_FRAME_DURATION_40_MS  \
     : (duration_ms) == 60  ? ESP_OPUS_ENC_FRAME_DURATION_60_MS  \
     : (duration_ms) == 80  ? ESP_OPUS_ENC_FRAME_DURATION_80_MS  \
     : (duration_ms) == 100 ? ESP_OPUS_ENC_FRAME_DURATION_100_MS \
     : (duration_ms) == 120 ? ESP_OPUS_ENC_FRAME_DURATION_120_MS \
                            : -1)

#define AS_OPUS_ENC_CONFIG()                                                                   \
    {                                                                                          \
        .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,                                              \
        .channel = ESP_AUDIO_MONO,                                                             \
        .bits_per_sample = ESP_AUDIO_BIT16,                                                    \
        .bitrate = ESP_OPUS_BITRATE_AUTO,                                                      \
        .frame_duration =                                                                      \
            (esp_opus_enc_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(OPUS_FRAME_DURATION_MS), \
        .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,                                    \
        .complexity = 0,                                                                       \
        .enable_fec = false,                                                                   \
        .enable_dtx = true,                                                                    \
        .enable_vbr = true,                                                                    \
    }

struct AudioServiceCallbacks {
    std::function<void(void)> on_send_queue_available;
    std::function<void(const std::string&)> on_wake_word_detected;
    std::function<void(bool)> on_vad_change;
    std::function<void(void)> on_audio_testing_queue_full;
    // Fired when the decode/playback queues and their in-flight work are drained.
    std::function<void(void)> on_playback_drained;
    std::function<void(uint32_t playback_id, uint32_t media_position_ms)> on_playback_progress;
};

enum AudioTaskType {
    kAudioTaskTypeEncodeToSendQueue,
    kAudioTaskTypeEncodeToTestingQueue,
    kAudioTaskTypeDecodeToPlaybackQueue,
};

struct AudioTask {
    AudioTaskType type;
    std::vector<int16_t> pcm;
    uint32_t timestamp = 0;
    uint32_t playback_id = 0;
    uint32_t media_position_ms = 0;
};

struct DebugStatistics {
    uint32_t input_count = 0;
    uint32_t decode_count = 0;
    uint32_t encode_count = 0;
    uint32_t playback_count = 0;
    uint32_t encode_drop_count = 0;
    // Playback-path diagnostics (discussion stutter investigation): packets
    // dropped on the way to the decoder are silent today, which makes
    // "one frame missing every few hundred ms" indistinguishable from a
    // slow network. Count them, plus queue high-water marks and the
    // decode/output latencies, so one speaking turn can be classified
    // from logs alone (starved sender vs dropped packets vs slow output).
    uint32_t decode_push_count = 0;
    uint32_t decode_drop_full_count = 0;
    uint32_t decode_drop_generation_count = 0;
    uint32_t incoming_drop_not_speaking_count = 0;
    uint32_t decode_queue_hwm = 0;
    uint32_t playback_queue_hwm = 0;
    uint32_t max_decode_us = 0;
    uint32_t max_output_us = 0;
    uint32_t max_output_gap_ms = 0;
    uint32_t output_underrun_count = 0;
    // Arrival-side pacing: entry-to-entry gap between PushPacket calls
    // (network delivery cadence as seen by the receive task) and time
    // spent blocked waiting for queue space. Large arrival gaps with
    // small waits mean packets arrive late in clusters; large waits mean
    // device consumption (decode/output) is the bottleneck.
    uint32_t max_push_gap_ms = 0;
    uint32_t push_gap_slow_count = 0;
    uint32_t max_push_wait_ms = 0;
    uint32_t push_wait_count = 0;
};

class AudioService {
public:
    AudioService();
    ~AudioService();

    void Initialize(AudioCodec* codec);
    void Start();
    void Stop();
    void EncodeWakeWord();
    std::unique_ptr<AudioStreamPacket> PopWakeWordPacket();
    const std::string& GetLastWakeWord() const;
    std::vector<std::string> GetWakeWords() const;
    bool IsVoiceDetected() const { return voice_detected_; }
    bool IsIdle();
    bool IsPlaybackIdle();
    bool IsWakeWordRunning() const {
        return xEventGroupGetBits(event_group_) & AS_EVENT_WAKE_WORD_RUNNING;
    }
    bool IsAudioProcessorRunning() const {
        return xEventGroupGetBits(event_group_) & AS_EVENT_AUDIO_PROCESSOR_RUNNING;
    }
    bool IsAfeWakeWord();
    size_t GetSendQueueSize();
    uint32_t GetSentPacketCount() const { return sent_packet_count_; }

    void EnableWakeWordDetection(bool enable);
    void ReleaseWakeWordResources();
    void EnableVoiceProcessing(bool enable);
    void EnableAudioTesting(bool enable);
    void EnableDeviceAec(bool enable);

    /**
     * Drop uplink frames the local VAD calls silence.
     *
     * Realtime mode keeps the microphone open while the server streams TTS so the
     * user can talk over it, but the echo canceller leaves a residue that a
     * server-side VAD reads as speech and interrupts on. Enabling the gate
     * during playback means only frames the device itself considers speech are
     * uploaded, which keeps full-duplex interruption working for real speech.
     *
     * The gate additionally requires the local VAD to stay on speech for
     * kUplinkVadHoldMs before any frame is uploaded: AEC residue shows up as
     * short, intermittent vad=1 bursts (measured rms 1600~9400 during playback),
     * while a real barge-in is sustained. Without the hold, the very first
     * residue frame opens the uplink and the server transcribes the assistant's
     * own voice as a user turn.
     */
    void SetUplinkVadGate(bool enabled) {
        vad_gate_uplink_ = enabled;
        if (!enabled) {
            uplink_hold_buffer_.clear();
            uplink_over_gate_run_ = 0;
        }
    }

    /**
     * Hard-mute all uplink frames regardless of local VAD.
     *
     * The VAD gate is not enough for the short tail after TTS: AEC residue can
     * still be classified as speech, which is then transcribed as a user turn.
     */
    void SetUplinkMuted(bool muted) {
        uplink_muted_ = muted;
        if (muted) {
            uplink_hold_buffer_.clear();
            uplink_over_gate_run_ = 0;
        }
    }

    void SetCallbacks(AudioServiceCallbacks& callbacks);

    /**
     * Upload the raw microphone signal instead of the AFE result.
     *
     * On this board the AFE output is 5~20x louder than the microphone signal
     * and its VAD reports speech continuously, so ASR hallucinates user turns
     * out of the amplified noise floor. The uplink is closed while the
     * assistant speaks, so the echo canceller is not needed on this path.
     */
    void SetRawUplink(bool enabled) {
        if (audio_engine_ != nullptr) {
            audio_engine_->SetRawUplink(enabled);
        }
    }

    /**
     * Frames handed to the speaker so far. Application uses it to tell "the
     * server said the reply is over" from "the reply never reached us at all":
     * a tts stop that arrives with this counter unchanged since Speaking began
     * is premature.
     */
    uint32_t GetPlaybackCount() const { return debug_statistics_.playback_count; }

    // Playback diagnostics accessors (see DebugStatistics). Maxima/underrun
    // are per-turn figures reset by ResetPlaybackDiagMaxima() at Speaking
    // entry; drop/push counters are cumulative, callers snapshot deltas.
    void ResetPlaybackDiagMaxima();
    void NoteIncomingAudioDroppedNotSpeaking() { debug_statistics_.incoming_drop_not_speaking_count++; }
    uint32_t GetDecodePushCount() const { return debug_statistics_.decode_push_count; }
    uint32_t GetDecodeDropFullCount() const { return debug_statistics_.decode_drop_full_count; }
    uint32_t GetDecodeDropGenerationCount() const { return debug_statistics_.decode_drop_generation_count; }
    uint32_t GetIncomingDropNotSpeakingCount() const { return debug_statistics_.incoming_drop_not_speaking_count; }
    uint32_t GetDecodeQueueHwm() const { return debug_statistics_.decode_queue_hwm; }
    uint32_t GetPlaybackQueueHwm() const { return debug_statistics_.playback_queue_hwm; }
    uint32_t GetMaxDecodeUs() const { return debug_statistics_.max_decode_us; }
    uint32_t GetMaxOutputUs() const { return debug_statistics_.max_output_us; }
    uint32_t GetMaxOutputGapMs() const { return debug_statistics_.max_output_gap_ms; }
    uint32_t GetOutputUnderrunCount() const { return debug_statistics_.output_underrun_count; }
    uint32_t GetMaxPushGapMs() const { return debug_statistics_.max_push_gap_ms; }
    uint32_t GetPushGapSlowCount() const { return debug_statistics_.push_gap_slow_count; }
    uint32_t GetMaxPushWaitMs() const { return debug_statistics_.max_push_wait_ms; }
    uint32_t GetPushWaitCount() const { return debug_statistics_.push_wait_count; }
    size_t GetDecodeQueueSize();
    size_t GetPlaybackQueueSize();

    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait = false);
    std::unique_ptr<AudioStreamPacket> PopPacketFromSendQueue();
    void PlaySound(const std::string_view& sound);
    bool ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples);
    void ResetDecoder();
    void SetModelsList(srmodel_list_t* models_list);

private:
    AudioCodec* codec_ = nullptr;
    AudioServiceCallbacks callbacks_;
    std::unique_ptr<AudioEngine> audio_engine_;
    std::unique_ptr<AudioDebugger> audio_debugger_;
    void* opus_encoder_ = nullptr;
    void* opus_decoder_ = nullptr;
    std::mutex decoder_mutex_;
    std::mutex input_resampler_mutex_;
    esp_ae_rate_cvt_handle_t input_resampler_ = nullptr;
    esp_ae_rate_cvt_handle_t output_resampler_ = nullptr;

    // Encoder/Decoder state
    int encoder_sample_rate_ = 16000;
    int encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int encoder_frame_size_ = 0;
    int encoder_outbuf_size_ = 0;
    int decoder_sample_rate_ = 0;
    int decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int decoder_frame_size_ = 0;
    DebugStatistics debug_statistics_;
    int64_t last_output_end_us_ = 0;
    int64_t last_push_entry_us_ = 0;
    std::atomic<uint32_t> sent_packet_count_{0};
    int64_t last_encode_drop_log_time_ = 0;
    srmodel_list_t* models_list_ = nullptr;

    EventGroupHandle_t event_group_;

    // Audio encode / decode
    TaskHandle_t audio_input_task_handle_ = nullptr;
    TaskHandle_t audio_output_task_handle_ = nullptr;
    TaskHandle_t opus_codec_task_handle_ = nullptr;
    std::mutex audio_queue_mutex_;
    std::condition_variable audio_queue_cv_;
    // Testing records up to AUDIO_TESTING_MAX_DURATION_MS, then swaps into the
    // decode queue. Both queues must share this capacity so swap() is valid.
    static constexpr size_t kAudioTestingPacketCapacity =
        AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, kAudioTestingPacketCapacity> audio_decode_queue_;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, MAX_SEND_PACKETS_IN_QUEUE> audio_send_queue_;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, kAudioTestingPacketCapacity>
        audio_testing_queue_;
    FixedQueue<AudioTask, MAX_ENCODE_TASKS_IN_QUEUE> audio_encode_queue_;
    FixedQueue<AudioTask, MAX_PLAYBACK_TASKS_IN_QUEUE> audio_playback_queue_;
    bool decode_in_flight_ = false;
    bool output_in_flight_ = false;
    bool playback_drained_notified_ = true;
    uint32_t playback_generation_ = 0;
    // For server AEC
    FixedQueue<uint32_t, MAX_TIMESTAMPS_IN_QUEUE> timestamp_queue_;

    bool audio_engine_initialized_ = false;
    bool voice_detected_ = false;
    bool vad_gate_uplink_ = false;
    bool uplink_muted_ = false;
    // A few frames kept while the level gate is closed, flushed as soon as a
    // frame passes it so a real barge-in keeps its first syllables.
    // Bounded ring of frames held while a loud run is still building (see
    // UPLINK_GATE_MIN_CONSECUTIVE_FRAMES). A deque, not a vector: the ring
    // drops from the front when it is full, and a vector would copy the whole
    // buffer on every erase(begin()).
    std::deque<std::vector<int16_t>> uplink_hold_buffer_;
    // Consecutive frames above UPLINK_MIN_RMS_DURING_PLAYBACK while the gate
    // is closed. See UPLINK_GATE_MIN_CONSECUTIVE_FRAMES: the canceller's
    // post-utterance overshoot can reach 23000 on a near-silent microphone, so
    // the level alone does not mean "the user is talking".
    int uplink_over_gate_run_ = 0;
#if CONFIG_USE_DEVICE_AEC
    bool device_aec_enabled_ = true;
#else
    bool device_aec_enabled_ = false;
#endif
    std::atomic<bool> service_stopped_{true};
    std::atomic<bool> audio_input_need_warmup_{false};

    esp_timer_handle_t audio_power_timer_ = nullptr;
    std::chrono::steady_clock::time_point last_input_time_;
    std::chrono::steady_clock::time_point last_output_time_;

    void AudioInputTask();
    void AudioOutputTask();
    void OpusCodecTask();
    void PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm);
    bool InitializeAudioEngine();
    void SetDecodeSampleRate(int sample_rate, int frame_duration);
    void CheckAndUpdateAudioPowerState();
    bool IsPlaybackDrainedLocked() const;
    bool MarkPlaybackDrainedLocked();
};

#endif
