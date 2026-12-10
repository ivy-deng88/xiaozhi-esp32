#ifndef AUDIO_ENGINE_H
#define AUDIO_ENGINE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <model_path.h>

#include "audio_codec.h"

class AudioEngine {
public:
    virtual ~AudioEngine() = default;

    virtual bool Initialize(AudioCodec* codec, int frame_duration_ms, srmodel_list_t* models_list) = 0;
    virtual void Feed(std::vector<int16_t>&& data) = 0;

    virtual void EnableWakeWordDetection(bool enable) = 0;
    virtual void EnableVoiceProcessing(bool enable) = 0;
    virtual void EnableDeviceAec(bool enable) = 0;

    virtual bool HasWakeWord() const = 0;
    virtual bool IsWakeWordDetectionEnabled() const = 0;
    virtual bool IsVoiceProcessingEnabled() const = 0;
    virtual bool IsAfeWakeWord() const = 0;
    virtual std::vector<std::string> GetWakeWords() const = 0;
    virtual size_t GetFeedSize() const = 0;

    virtual void OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback) = 0;
    virtual void OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) = 0;
    virtual void OnVadStateChange(std::function<void(bool speaking)> callback) = 0;

    virtual void EncodeWakeWordData() = 0;
    virtual bool GetWakeWordOpus(std::vector<uint8_t>& opus) = 0;
    virtual const std::string& GetLastDetectedWakeWord() const = 0;

    /**
     * Send the unprocessed microphone signal to the output callback instead of
     * the AFE result.
     *
     * The AFE output on this board is 5~20x louder than the microphone signal
     * it was built from (measured `AFE voice out rms=969~13500` against a
     * `DualMicAudio rms` of ~300), and its VAD reports speech continuously even
     * in a silent room. Feeding that to the server makes ASR hallucinate user
     * turns out of amplified noise, e.g. a welcome greeting coming back as
     * "你好，我是小天。".
     *
     * The uplink is closed while the assistant speaks, so the echo canceller is
     * not needed on this path; the AFE keeps running for the wake word and for
     * the DOA voice-activity signal.
     */
    virtual void SetRawUplink(bool enabled) { (void)enabled; }
};

#endif
