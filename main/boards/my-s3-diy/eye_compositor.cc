#include "eye_compositor.h"

#include <cmath>
#include <cstring>

#include <esp_log.h>
#include <esp_random.h>

namespace {

#define TAG "EyeCompositor"

struct ExpressionPose {
    float gaze_x;
    float gaze_y;
    float iris_scale;
    float pupil_scale;
    float openness;
    float lid_curve;
    float lower_lift;
    bool blink;
    bool tear;
    int duration_ms;
};

// Index order must match EyeExpression.
const ExpressionPose kExpressionPoses[] = {
    // default
    {0.00f, 0.00f, 1.00f, 1.00f, 1.00f, 0.00f, 0.00f, true, false, 0},
    // happy (喜): clearly narrower smile eyes, slightly larger pupil
    {0.02f, 0.06f, 1.03f, 1.06f, 0.42f, 0.16f, 0.02f, true, false, 3000},
    // angry (怒): narrowed lid, small pupil, short forward gaze
    {0.06f, 0.02f, 0.94f, 0.80f, 0.42f, -0.06f, 0.00f, true, false, 2500},
    // sad (哀): down-left gaze, droopy lower lid, brief tear
    {-0.18f, 0.16f, 0.96f, 0.92f, 0.62f, 0.08f, 0.12f, true, true, 3000},
    // laughing (乐): tighter squint, iris centred in a narrow slit
    {0.00f, 0.02f, 1.00f, 1.00f, 0.12f, 0.12f, 0.06f, false, false, 1600},
    // thinking: look up-left, slightly smaller pupil, slow drift added in Tick()
    {-0.55f, -0.45f, 0.94f, 0.96f, 0.86f, 0.00f, 0.00f, true, false, 2500},
    // surprised: eyes wide open, small pupil, brief hold
    {0.00f, -0.08f, 1.12f, 0.74f, 1.00f, 0.00f, 0.00f, false, false, 1500},
    // relaxed / sleepy: half-open eyes, slow blink added in Tick()
    {0.00f, 0.12f, 0.92f, 0.90f, 0.55f, 0.05f, 0.05f, true, false, 3500},
};

constexpr int64_t kExpressionFadeInUs = 200 * 1000;
constexpr int64_t kExpressionFadeOutUs = 350 * 1000;

// Blink timing. At the ~16 fps eye refresh rate a short 150 ms blink only
// covers 2 frames and often skips the fully-closed pose, which reads as a
// twitch. A fast close, a short fully-closed hold and a slower opening make
// the blink unambiguous and crisp.
constexpr int64_t kBlinkCloseUs = 60 * 1000;
constexpr int64_t kBlinkHoldUs = 70 * 1000;
constexpr int64_t kBlinkOpenUs = 110 * 1000;
constexpr int64_t kBlinkTotalUs = kBlinkCloseUs + kBlinkHoldUs + kBlinkOpenUs;

float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

float Lerp(float a, float b, float t) { return a + (b - a) * t; }

int RandomRange(int lo, int hi) {
    if (hi <= lo) {
        return lo;
    }
    return lo + (int)(esp_random() % (uint32_t)(hi - lo + 1));
}

EyeExpression ResolveExpression(const char* emotion) {
    if (emotion == nullptr) {
        return EyeExpression::kDefault;
    }
    // English / Chinese names.
    if (strcmp(emotion, "happy") == 0 || strcmp(emotion, "喜") == 0 ||
        strcmp(emotion, "glad") == 0 || strcmp(emotion, "delighted") == 0) {
        return EyeExpression::kHappy;
    }
    if (strcmp(emotion, "laughing") == 0 || strcmp(emotion, "乐") == 0 ||
        strcmp(emotion, "joy") == 0 ||
        // Legacy names that read as "amused".
        strcmp(emotion, "funny") == 0 || strcmp(emotion, "silly") == 0 ||
        strcmp(emotion, "delicious") == 0) {
        return EyeExpression::kLaughing;
    }
    if (strcmp(emotion, "angry") == 0 || strcmp(emotion, "怒") == 0 ||
        strcmp(emotion, "mad") == 0) {
        return EyeExpression::kAngry;
    }
    if (strcmp(emotion, "sad") == 0 || strcmp(emotion, "哀") == 0 ||
        strcmp(emotion, "crying") == 0 || strcmp(emotion, "upset") == 0) {
        return EyeExpression::kSad;
    }
    if (strcmp(emotion, "thinking") == 0 || strcmp(emotion, "思考") == 0) {
        return EyeExpression::kThinking;
    }
    if (strcmp(emotion, "surprised") == 0 || strcmp(emotion, "shocked") == 0 ||
        strcmp(emotion, "惊") == 0 || strcmp(emotion, "惊讶") == 0) {
        return EyeExpression::kSurprised;
    }
    if (strcmp(emotion, "sleepy") == 0 || strcmp(emotion, "relaxed") == 0 ||
        strcmp(emotion, "cool") == 0 || strcmp(emotion, "困") == 0 ||
        strcmp(emotion, "放松") == 0) {
        return EyeExpression::kRelaxed;
    }
    // neutral / robot_2 / winking / confused / loving / kissy / embarrassed /
    // confident / anything unknown -> default.
    return EyeExpression::kDefault;
}

const ExpressionPose& PoseFor(EyeExpression expression) {
    return kExpressionPoses[static_cast<int>(expression)];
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
    manual_gaze_x_ = Clampf(x, -1.0f, 1.0f);
    manual_gaze_y_ = Clampf(y, -1.0f, 1.0f);
    gaze_override_ = true;
}

void EyeCompositor::SetGazeAngle(float degrees) {
    // +-90 degrees maps onto the full horizontal travel of the eyeball.
    SetGaze(Clampf(degrees / 90.0f, -1.0f, 1.0f), manual_gaze_y_);
}

void EyeCompositor::SetGazeRaw(int x, int y) {
    SetGaze((x - 512) / 512.0f, (y - 512) / 512.0f);
}

void EyeCompositor::SetBlinkEnabled(bool enabled) { blink_enabled_ = enabled; }

void EyeCompositor::SetIrisScale(float scale) {
    manual_iris_scale_ = Clampf(scale, 0.6f, 1.4f);
    iris_override_ = true;
}

void EyeCompositor::ApplyModePose() {
    // Local state feedback is intentionally weak. The actual visible identity
    // comes from the expression preset; mode only supplies a neutral base.
    gaze_override_ = false;
    iris_override_ = false;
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

void EyeCompositor::ApplyExpression(EyeExpression expression, int duration_ms) {
    expression_ = expression;
    const ExpressionPose& pose = PoseFor(expression);

    if (expression == EyeExpression::kDefault || duration_ms <= 0) {
        expression_start_us_ = -1;
        expression_duration_us_ = 0;
    } else {
        expression_start_us_ = last_tick_us_ == 0 ? -1 : last_tick_us_;
        expression_duration_us_ = (int64_t)duration_ms * 1000LL;
    }

    static const char* const kExpressionNames[] = {
        "default", "happy(喜)", "angry(怒)", "sad(哀)", "laughing(乐)",
        "thinking(思考)", "surprised(惊)", "relaxed(困/放松)"};
    ESP_LOGI(TAG, "Eye expression -> %s (%d ms)", kExpressionNames[static_cast<int>(expression)],
             expression == EyeExpression::kDefault ? 0 : duration_ms);
}

bool EyeCompositor::ApplyEmotion(const char* emotion) {
    return ApplyEmotion(emotion, PoseFor(ResolveExpression(emotion)).duration_ms);
}

bool EyeCompositor::ApplyEmotion(const char* emotion, int duration_ms) {
    if (emotion == nullptr) {
        return false;
    }
    ApplyExpression(ResolveExpression(emotion), duration_ms);
    return true;
}

void EyeCompositor::Tick(int64_t now_us) {
    if (last_tick_us_ == 0) {
        last_tick_us_ = now_us;
        next_blink_us_ = now_us + RandomRange(1500, 4000) * 1000LL;
    }
    float dt = Clampf((now_us - last_tick_us_) / 1000000.0f, 0.0f, 0.5f);
    last_tick_us_ = now_us;

    // Expression blend: fade in, hold, fade out. A neutral/default emotion
    // simply starts the fade-out from the current blend value.
    if (expression_start_us_ >= 0 && expression_duration_us_ > 0) {
        const int64_t elapsed = now_us - expression_start_us_;
        if (elapsed < kExpressionFadeInUs) {
            expression_blend_ = Clampf((float)elapsed / (float)kExpressionFadeInUs, 0.0f, 1.0f);
        } else if (elapsed < expression_duration_us_) {
            expression_blend_ = 1.0f;
        } else if (elapsed < expression_duration_us_ + kExpressionFadeOutUs) {
            expression_blend_ =
                1.0f - (float)(elapsed - expression_duration_us_) / (float)kExpressionFadeOutUs;
        } else {
            expression_blend_ = 0.0f;
            expression_start_us_ = -1;
            expression_ = EyeExpression::kDefault;
        }
    } else if (expression_blend_ > 0.0f) {
        expression_blend_ -= dt / (kExpressionFadeOutUs / 1000000.0f);
        if (expression_blend_ <= 0.0f) {
            expression_blend_ = 0.0f;
            expression_ = EyeExpression::kDefault;
        }
    }

    const ExpressionPose& pose = PoseFor(expression_);
    const float blend = expression_blend_;

    // Base pose comes from the mode, or from a manual gaze/iris override
    // (reserved for DOA). Expressions override it while active.
    float base_gaze_x = 0.0f;
    float base_gaze_y = 0.0f;
    float base_iris = iris_override_ ? manual_iris_scale_ : 1.0f;
    if (gaze_override_) {
        base_gaze_x = manual_gaze_x_;
        base_gaze_y = manual_gaze_y_;
    }
    gaze_x_ = Lerp(base_gaze_x, pose.gaze_x, blend);
    gaze_y_ = Lerp(base_gaze_y, pose.gaze_y, blend);
    iris_scale_ = Lerp(base_iris, pose.iris_scale, blend);
    pupil_scale_ = Lerp(1.0f, pose.pupil_scale, blend);
    base_openness_ = Lerp(1.0f, pose.openness, blend);
    lid_curve_ = pose.lid_curve * blend;
    lower_lift_ = pose.lower_lift * blend;
    tear_ = pose.tear && blend > 0.60f;

    // A tear slides down the lower lid and fades in/out instead of sitting
    // on the eye as a static dot. One cycle repeats about every 1.6 s.
    if (tear_ && expression_start_us_ >= 0) {
        const float elapsed_s = (now_us - expression_start_us_) / 1000000.0f;
        constexpr float kTearCycleS = 1.6f;
        const float p = fmodf(elapsed_s, kTearCycleS) / kTearCycleS;
        tear_y_ = 0.40f + 0.32f * p;
        tear_alpha_ = sinf(p * 3.14159265f);
        if (elapsed_s < 0.15f) {
            tear_alpha_ = 0.0f;
        }
    } else {
        tear_alpha_ = 0.0f;
    }

    // Weak state animation: just enough local feedback, never a big sweep.
    if (mode_start_us_ == 0) {
        mode_start_us_ = now_us;
    }
    const float mt = (now_us - mode_start_us_) / 1000000.0f;
    switch (mode_) {
        case EyeMode::kIdle:
            anim_x_ = 0.06f * sinf(mt * 0.50f);
            anim_y_ = 0.04f * sinf(mt * 0.35f + 1.2f);
            break;
        case EyeMode::kListening:
            anim_x_ = 0.08f * sinf(mt * 1.10f);
            anim_y_ = 0.02f * sinf(mt * 1.80f);
            break;
        case EyeMode::kThinking:
            anim_x_ = 0.06f * sinf(mt * 1.30f);
            anim_y_ = 0.05f * cosf(mt * 1.30f);
            break;
        case EyeMode::kSpeaking:
            anim_x_ = 0.03f * sinf(mt * 2.00f);
            anim_y_ = 0.08f * sinf(mt * 6.00f);
            break;
    }

    // The thinking expression adds a slow circular drift around the up-left
    // pose while it is active.
    if (expression_ == EyeExpression::kThinking && expression_blend_ > 0.0f) {
        anim_x_ += 0.07f * sinf(mt * 1.30f) * expression_blend_;
        anim_y_ += 0.07f * cosf(mt * 1.30f) * expression_blend_;
    }

    // Critically damped-ish smoothing towards the gaze target (~180 ms).
    float alpha = Clampf(dt * 6.0f, 0.0f, 1.0f);
    cur_x_ += (gaze_x_ - cur_x_) * alpha;
    cur_y_ += (gaze_y_ - cur_y_) * alpha;

    // Blink state machine. The expression controls the base openness; blink
    // only multiplies it so blinks still close fully during a smile.
    const bool blink_allowed = blend > 0.5f ? pose.blink : blink_enabled_;
    if (blink_start_us_ >= 0) {
        int64_t elapsed = now_us - blink_start_us_;
        if (elapsed >= blink_duration_us_) {
            blink_start_us_ = -1;
            blink_factor_ = 1.0f;
        } else if (elapsed < kBlinkCloseUs) {
            float p = (float)elapsed / (float)kBlinkCloseUs;
            p = p * p * (3.0f - 2.0f * p);
            blink_factor_ = 1.0f - p;
        } else if (elapsed < kBlinkCloseUs + kBlinkHoldUs) {
            blink_factor_ = 0.0f;
        } else {
            float p =
                (float)(elapsed - kBlinkCloseUs - kBlinkHoldUs) / (float)kBlinkOpenUs;
            p = Clampf(p, 0.0f, 1.0f);
            p = p * p * (3.0f - 2.0f * p);
            blink_factor_ = p;
        }
    } else {
        blink_factor_ = 1.0f;
        if (blink_allowed && now_us >= next_blink_us_) {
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
            if (expression_ == EyeExpression::kRelaxed && blend > 0.5f) {
                lo = 4000;
                hi = 7000;
            }
            next_blink_us_ = now_us + blink_duration_us_ + RandomRange(lo, hi) * 1000LL;
        }
    }

    openness_ = Clampf(base_openness_ * blink_factor_, 0.0f, 1.0f);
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
    const float ring_r = iris_r * 0.92f;
    float pupil_r = 0.22f * iris_scale_ * pupil_scale_;
    if (pupil_r > ring_r * 0.90f) {
        pupil_r = ring_r * 0.90f;
    }
    const float hl_r2 = 0.085f * 0.085f;
    const float hl2_r2 = 0.038f * 0.038f;
    constexpr float kTearX = 0.50f;  // lower-outer corner, away from the pupil
    const uint16_t tear_color = Blend(style_->iris, style_->iris_inner, 0.25f);
    const uint16_t tear_wet_color = Blend(style_->iris_inner, style_->highlight, 0.55f);

    // 0 = fully open, 1 = shut. Both lids travel towards a meeting line just
    // below the centre; the bow flattens as they close so they meet cleanly.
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
                const float bow = (1.0f - nx * nx);
                const float arc = 0.22f * bow * (1.0f - lid);
                // lid_curve shifts BOTH lid margins along the same arc, so a
                // fully closed eye becomes a `^^` smile instead of a slit.
                // Positive: upward arc (happy/laughing); negative: furrow (angry).
                const float upper_cover = upper_edge - arc - lid_curve_ * bow;
                const float lower_cover = lower_edge + arc - lid_curve_ * bow + lower_lift_ * bow;
                const bool upper_lid = ny < upper_cover;
                const bool lower_lid = ny > lower_cover;
                if (upper_lid || lower_lid) {
                    const float crease_dist =
                        upper_lid ? (upper_cover - ny) : (ny - lower_cover);
                    const bool wet_lower_lid = lower_lid && tear_ && tear_alpha_ > 0.10f;
                    const float crease_width = wet_lower_lid ? 0.034f : 0.022f;
                    if (crease_dist < crease_width) {
                        row[x] = wet_lower_lid
                                     ? Blend(style_->eyelid, tear_wet_color,
                                             0.55f + 0.35f * tear_alpha_)
                                     : Blend(style_->eyelid, style_->sclera_edge, 0.35f);
                    } else {
                        row[x] = style_->eyelid;
                    }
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

            // Teardrop on the lower-outer corner: pointed top, round bottom,
            // dark blue body with an outline and a bright highlight.
            if (tear_ && tear_alpha_ > 0.0f) {
                constexpr float kTearHalfH = 0.110f;
                const float dy = ny - tear_y_;
                const float taper = Clampf(1.0f + dy / kTearHalfH, 0.0f, 1.0f);
                const float half_w = 0.022f + 0.040f * taper;
                const float tx = (nx - kTearX) / half_w;
                const float ty = dy / kTearHalfH;
                const float q = tx * tx + ty * ty;
                if (q < 1.0f) {
                    if (q > 0.70f) {
                        row[x] = Blend(row[x], style_->iris_ring, 0.90f * tear_alpha_);
                    } else {
                        row[x] = Blend(row[x], tear_color, 0.95f * tear_alpha_);
                    }
                    const float hx = nx - (kTearX - 0.018f);
                    const float hy = ny - (tear_y_ - 0.040f);
                    if (hx * hx + hy * hy < 0.0010f) {
                        row[x] = Blend(row[x], style_->highlight, 0.90f * tear_alpha_);
                    }
                }
            }
        }
    }
}
