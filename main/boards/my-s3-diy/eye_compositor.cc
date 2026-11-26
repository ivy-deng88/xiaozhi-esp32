#include "eye_compositor.h"

#include <cmath>
#include <cstring>

#include <esp_log.h>
#include <esp_random.h>

namespace {

#define TAG "EyeCompositor"

struct EmotionPreset {
    const char* name;
    int16_t gaze_x;  // 0..1023, 512 = centre
    int16_t gaze_y;
    bool blink;
    float iris_scale;
};

// Ported from the RoPet eye project: the coordinate pair is the normalised
// eyeball position that gives each emotion its expression.
const EmotionPreset kEmotions[] = {
    {"neutral", 505, 805, true, 1.00f},      {"happy", 520, 1005, true, 1.02f},
    {"laughing", 500, 1015, true, 1.00f},    {"funny", 520, 25, true, 1.05f},
    {"sad", 265, 335, true, 0.96f},          {"angry", 700, 510, true, 0.94f},
    {"crying", 514, 100, true, 0.98f},       {"loving", 510, 540, true, 1.08f},
    {"embarrassed", 1000, 510, true, 0.98f}, {"surprised", 150, 445, true, 1.18f},
    {"shocked", 985, 615, true, 1.20f},      {"thinking", 65, 670, true, 0.98f},
    {"winking", 510, 520, false, 1.00f},     {"cool", 510, 510, true, 1.00f},
    {"relaxed", 510, 490, true, 0.92f},      {"delicious", 510, 490, true, 1.00f},
    {"kissy", 1015, 510, true, 1.04f},       {"confident", 890, 650, true, 0.98f},
    {"sleepy", 535, 605, true, 0.90f},       {"silly", 515, 750, true, 1.02f},
    {"confused", 1020, 1020, true, 1.00f},
};

constexpr int kEmotionCount = sizeof(kEmotions) / sizeof(kEmotions[0]);

// Blink timing. At the ~16 fps eye refresh rate a short 150 ms blink only
// covers 2 frames and often skips the fully-closed pose, which reads as a
// twitch. A fast close, a short fully-closed hold (longer than one frame) and
// a slightly slower opening make the blink unambiguous and crisp.
constexpr int64_t kBlinkCloseUs = 60 * 1000;
constexpr int64_t kBlinkHoldUs = 70 * 1000;
constexpr int64_t kBlinkOpenUs = 110 * 1000;
constexpr int64_t kBlinkTotalUs = kBlinkCloseUs + kBlinkHoldUs + kBlinkOpenUs;

float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

int RandomRange(int lo, int hi) {
    if (hi <= lo) {
        return lo;
    }
    return lo + (int)(esp_random() % (uint32_t)(hi - lo + 1));
}

}  // namespace

EyeCompositor::EyeCompositor(int width, int height)
    : width_(width), height_(height), style_(EyeStyleDefault()) {}

void EyeCompositor::SetStyle(const EyeStyle* style) {
    if (style != nullptr) {
        style_ = style;
    }
}

void EyeCompositor::SetGaze(float x, float y) {
    gaze_x_ = Clampf(x, -1.0f, 1.0f);
    gaze_y_ = Clampf(y, -1.0f, 1.0f);
}

void EyeCompositor::SetGazeAngle(float degrees) {
    // +-90 degrees maps onto the full horizontal travel of the eyeball.
    SetGaze(Clampf(degrees / 90.0f, -1.0f, 1.0f), gaze_y_);
}

void EyeCompositor::SetGazeRaw(int x, int y) { SetGaze((x - 512) / 512.0f, (y - 512) / 512.0f); }

void EyeCompositor::SetBlinkEnabled(bool enabled) { blink_enabled_ = enabled; }

void EyeCompositor::SetIrisScale(float scale) { iris_scale_ = Clampf(scale, 0.6f, 1.4f); }

void EyeCompositor::ApplyModePose() {
    switch (mode_) {
        case EyeMode::kIdle:
            gaze_x_ = 0.0f;
            gaze_y_ = 0.0f;
            iris_scale_ = 1.0f;
            break;
        case EyeMode::kListening:
            gaze_x_ = 0.0f;
            gaze_y_ = -0.05f;
            // Slightly dilated pupils read as "paying attention".
            iris_scale_ = 1.10f;
            break;
        case EyeMode::kThinking:
            // Look up and away, as if recalling something.
            gaze_x_ = -0.72f;
            gaze_y_ = -0.68f;
            iris_scale_ = 0.92f;
            break;
        case EyeMode::kSpeaking:
            gaze_x_ = 0.0f;
            gaze_y_ = 0.0f;
            iris_scale_ = 1.0f;
            break;
    }
    blink_enabled_ = true;
}

void EyeCompositor::SetMode(EyeMode mode) {
    if (mode_ == mode) {
        return;
    }
    mode_ = mode;
    mode_start_us_ = last_tick_us_;
    ApplyModePose();

    static const char* const kModeNames[] = {"idle", "listening", "thinking", "speaking"};
    ESP_LOGI(TAG, "Eye mode -> %s", kModeNames[static_cast<int>(mode_)]);
}

bool EyeCompositor::ApplyEmotion(const char* emotion) {
    if (emotion == nullptr) {
        return false;
    }
    // "neutral" is sent on every listening/idle transition. It must not erase
    // the pose of the current state animation.
    if (strcmp(emotion, "neutral") == 0 || strcmp(emotion, "robot_2") == 0) {
        ApplyModePose();
        return true;
    }
    if (strcmp(emotion, "thinking") == 0) {
        SetMode(EyeMode::kThinking);
        // The state pose (look up/away + small orbit) is clearer than the
        // generic emotion-table preset, so do not overwrite it below.
        ApplyModePose();
        return true;
    }
    for (int i = 0; i < kEmotionCount; ++i) {
        if (strcmp(kEmotions[i].name, emotion) == 0) {
            SetGazeRaw(kEmotions[i].gaze_x, kEmotions[i].gaze_y);
            SetBlinkEnabled(kEmotions[i].blink);
            SetIrisScale(kEmotions[i].iris_scale);
            return true;
        }
    }
    return false;
}

void EyeCompositor::Tick(int64_t now_us) {
    if (last_tick_us_ == 0) {
        last_tick_us_ = now_us;
        next_blink_us_ = now_us + RandomRange(1500, 4000) * 1000LL;
    }
    float dt = Clampf((now_us - last_tick_us_) / 1000000.0f, 0.0f, 0.5f);
    last_tick_us_ = now_us;

    // State animation: a small offset added after smoothing so it stays visible
    // even at the ~16 fps bring-up frame rate.
    if (mode_start_us_ == 0) {
        mode_start_us_ = now_us;
    }
    const float mt = (now_us - mode_start_us_) / 1000000.0f;
    switch (mode_) {
        case EyeMode::kIdle:
            anim_x_ = 0.12f * sinf(mt * 0.50f);
            anim_y_ = 0.08f * sinf(mt * 0.35f + 1.2f);
            break;
        case EyeMode::kListening:
            // Clear left-right scanning: this is the "I hear you" cue.
            anim_x_ = 0.60f * sinf(mt * 1.10f);
            anim_y_ = 0.05f * sinf(mt * 1.80f);
            break;
        case EyeMode::kThinking:
            // Small circular drift around the up/away pose.
            anim_x_ = 0.12f * sinf(mt * 1.30f);
            anim_y_ = 0.12f * cosf(mt * 1.30f);
            break;
        case EyeMode::kSpeaking:
            // Speech-like nodding, with a little side-to-side motion.
            anim_x_ = 0.08f * sinf(mt * 2.00f);
            anim_y_ = 0.32f * sinf(mt * 6.00f);
            break;
    }

    // Critically damped-ish smoothing towards the gaze target (~180 ms).
    float alpha = Clampf(dt * 6.0f, 0.0f, 1.0f);
    cur_x_ += (gaze_x_ - cur_x_) * alpha;
    cur_y_ += (gaze_y_ - cur_y_) * alpha;

    // Blink state machine.
    if (blink_start_us_ >= 0) {
        int64_t elapsed = now_us - blink_start_us_;
        if (elapsed >= blink_duration_us_) {
            blink_start_us_ = -1;
            openness_ = 1.0f;
        } else {
            if (elapsed < kBlinkCloseUs) {
                float p = (float)elapsed / (float)kBlinkCloseUs;
                p = p * p * (3.0f - 2.0f * p);
                openness_ = 1.0f - p;
            } else if (elapsed < kBlinkCloseUs + kBlinkHoldUs) {
                openness_ = 0.0f;
            } else {
                float p =
                    (float)(elapsed - kBlinkCloseUs - kBlinkHoldUs) / (float)kBlinkOpenUs;
                p = Clampf(p, 0.0f, 1.0f);
                p = p * p * (3.0f - 2.0f * p);
                openness_ = p;
            }
        }
    } else {
        openness_ = 1.0f;
        if (blink_enabled_ && now_us >= next_blink_us_) {
            blink_start_us_ = now_us;
            blink_duration_us_ = kBlinkTotalUs;
            int lo = 2500;
            int hi = 6000;
            switch (mode_) {
                case EyeMode::kSpeaking:
                    lo = 1400;
                    hi = 2800;
                    break;
                case EyeMode::kListening:
                    lo = 3000;
                    hi = 6500;
                    break;
                case EyeMode::kThinking:
                    lo = 2000;
                    hi = 4500;
                    break;
                default:
                    break;
            }
            next_blink_us_ = now_us + blink_duration_us_ + RandomRange(lo, hi) * 1000LL;
        }
    }
}

uint16_t EyeCompositor::Blend(uint16_t a, uint16_t b, float t) {
    if (t <= 0.0f) {
        return a;
    }
    if (t >= 1.0f) {
        return b;
    }
    int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
    int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
    int r = ar + (int)((br - ar) * t);
    int g = ag + (int)((bg - ag) * t);
    int bl = ab + (int)((bb - ab) * t);
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

void EyeCompositor::Render(uint16_t* out) {
    if (out == nullptr) {
        return;
    }

    const float radius = (float)(width_ < height_ ? width_ : height_) * 0.5f - 1.0f;
    const float cx = width_ * 0.5f;
    const float cy = height_ * 0.5f;

    // Eyeball travel is limited so the iris never leaves the sclera.
    const float ox = Clampf(cur_x_ + anim_x_, -1.0f, 1.0f) * 0.34f;
    const float oy = Clampf(cur_y_ + anim_y_, -1.0f, 1.0f) * 0.34f;

    const float iris_r = 0.50f * iris_scale_;
    const float pupil_r = 0.22f * iris_scale_;
    const float ring_r = iris_r * 0.92f;
    const float hl_r2 = 0.085f * 0.085f;
    const float hl2_r2 = 0.038f * 0.038f;

    // 0 = fully open, 1 = shut. Both lids travel towards a meeting line just
    // below the centre; the arc shrinks as they close so they meet cleanly
    // instead of leaving a slit. At full closure the eye is a dark lid with a
    // visible crease, not a featureless black disc.
    const float lid = 1.0f - openness_;
    constexpr float kMeetY = 0.40f;
    const float upper_edge = -1.0f + lid * (kMeetY + 1.0f);
    const float lower_edge = 1.0f - lid * (1.0f - kMeetY);
    const bool draw_highlight = openness_ > 0.35f;

    for (int y = 0; y < height_; ++y) {
        const float ny = ((float)y + 0.5f - cy) / radius;
        const float ny2 = ny * ny;
        uint16_t* row = out + (size_t)y * width_;

        for (int x = 0; x < width_; ++x) {
            const float nx = ((float)x + 0.5f - cx) / radius;
            const float r2 = nx * nx + ny2;

            if (r2 > 1.0f) {
                row[x] = style_->background;
                continue;
            }

            if (lid > 0.0f) {
                // The lid edges are bowed, but the bow flattens as the lids
                // meet so there is no permanent gap at full closure.
                const float arc = 0.22f * (1.0f - nx * nx) * (1.0f - lid);
                const float upper_cover = upper_edge - arc;
                const float lower_cover = lower_edge + arc;
                const bool upper_lid = ny < upper_cover;
                const bool lower_lid = ny > lower_cover;
                if (upper_lid || lower_lid) {
                    // A light crease along the lid margin makes the blink read
                    // clearly against the black background.
                    const float crease_dist =
                        upper_lid ? (upper_cover - ny) : (ny - lower_cover);
                    row[x] = (crease_dist < 0.022f)
                                 ? Blend(style_->eyelid, style_->sclera_edge, 0.35f)
                                 : style_->eyelid;
                    continue;
                }
            }

            const float dx = nx - ox;
            const float dy = ny - oy;
            const float d = sqrtf(dx * dx + dy * dy);

            if (d < pupil_r) {
                row[x] = style_->pupil;
            } else if (d < ring_r) {
                float t = (d - pupil_r) / (ring_r - pupil_r);
                row[x] = Blend(style_->iris_inner, style_->iris, t);
            } else if (d < iris_r) {
                row[x] = style_->iris_ring;
            } else {
                // Sclera, with a soft vignette towards the rim.
                float v = r2 > 0.72f ? (r2 - 0.72f) / 0.28f : 0.0f;
                row[x] = Blend(style_->sclera, style_->sclera_edge, v * 0.85f);
            }

            // Specular highlights sit on the iris/pupil only.
            if (draw_highlight && d < iris_r * 1.05f) {
                const float hx = nx - (ox - 0.15f);
                const float hy = ny - (oy - 0.17f);
                if (hx * hx + hy * hy < hl_r2) {
                    row[x] = style_->highlight;
                    continue;
                }
                const float sx = nx - (ox + 0.14f);
                const float sy = ny - (oy + 0.15f);
                if (sx * sx + sy * sy < hl2_r2) {
                    row[x] = Blend(row[x], style_->highlight, 0.55f);
                }
            }
        }
    }
}
