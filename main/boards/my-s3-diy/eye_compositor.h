#ifndef _MY_S3_DIY_EYE_COMPOSITOR_H_
#define _MY_S3_DIY_EYE_COMPOSITOR_H_

#include <cstdint>

#include "eye_style.h"

// Coarse device-state animation layered under the emotion presets.
enum class EyeMode {
    kIdle,
    kListening,
    kThinking,
    kSpeaking,
};

// Procedural eye renderer.
//
// Everything here is pure math on a pixel buffer: no LCD, no LVGL, no board
// dependency, so it can be unit tested on the host and reused by both panels.
// One frame is composed once and then pushed to both displays.
class EyeCompositor {
public:
    EyeCompositor(int width, int height);

    void SetStyle(const EyeStyle* style);
    const EyeStyle* style() const { return style_; }

    // Gaze target in normalised screen space: x/y each in [-1, 1],
    // positive x is to the right, positive y is downwards.
    void SetGaze(float x, float y);
    // Gaze from a horizontal bearing in degrees (-90 .. +90), 0 = straight ahead.
    void SetGazeAngle(float degrees);
    // Gaze from the 0..1023 coordinates used by the emotion table.
    void SetGazeRaw(int x, int y);

    void SetBlinkEnabled(bool enabled);
    void SetIrisScale(float scale);
    void SetMode(EyeMode mode);

    // Apply one of the 21 emotion presets. Returns false for unknown names.
    bool ApplyEmotion(const char* emotion);

    // Advance the animation state machine. Call once per frame.
    void Tick(int64_t now_us);

    // Render the current state into `out` (width * height RGB565 pixels).
    void Render(uint16_t* out);

    bool IsClosed() const { return openness_ < 0.05f; }

private:
    static uint16_t Blend(uint16_t a, uint16_t b, float t);
    void ApplyModePose();

    int width_;
    int height_;
    const EyeStyle* style_;

    EyeMode mode_ = EyeMode::kIdle;
    int64_t mode_start_us_ = 0;

    float gaze_x_ = 0.0f;  // target
    float gaze_y_ = 0.0f;
    float cur_x_ = 0.0f;  // smoothed current position
    float cur_y_ = 0.0f;
    float anim_x_ = 0.0f;  // state-animation offset, added after smoothing
    float anim_y_ = 0.0f;

    float iris_scale_ = 1.0f;
    bool blink_enabled_ = true;

    int64_t next_blink_us_ = 0;
    int64_t blink_start_us_ = -1;
    int64_t blink_duration_us_ = 0;
    int64_t last_tick_us_ = 0;
    float openness_ = 1.0f;
};

#endif  // _MY_S3_DIY_EYE_COMPOSITOR_H_
