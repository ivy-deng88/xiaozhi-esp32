#include "eye_compositor.h"

#include <cmath>
#include <cstdio>
#include <cstring>

#include <esp_log.h>
#include <esp_random.h>

namespace {

#define TAG "EyeCompositor"

constexpr float kPi = 3.14159265f;

// Keep blinks short and decisive. The cached neutral path presents every
// 60-80ms, so the original 60/70/110ms curve yields about four visible steps;
// a 700ms curve looked slow and exposed pacing variance as lingering tremble.
constexpr int64_t kBlinkCloseUs = 60 * 1000;
constexpr int64_t kBlinkHoldUs = 70 * 1000;
constexpr int64_t kBlinkOpenUs = 110 * 1000;

// Expression attack curves. Surprise/anger/laughing snap with an overshoot;
// sad/relaxed ease in slowly. The overshoot is what sells "pop!".
enum class AttackCurve { kSmooth, kSnapBack, kSlow };


struct ExpressionDef {
    EyeCompositor::Pose pose;
    int duration_ms;
    int attack_ms;
    AttackCurve attack;
    float intensity;     // default strength when no intensity is given
    bool blink_allowed;
    float blink_speed;   // >1 = slower blink (relaxed), <1 = snappier
};

// --- pose presets -----------------------------------------------------------
// Index order must match EyeExpression. Distances are screen-radius units.
// The default pose is the Larva neutral: tall narrow oval, hood over the
// top fifth, a lower pouch, small-ish iris, tops leaning together.

const EyeCompositor::Pose& DefaultPose() {
    static const EyeCompositor::Pose kDefault{};
    return kDefault;
}

// happy (喜): squashed wider, hood down into a smile arc, pouch up, bounce.
EyeCompositor::Pose HappyPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.80f; p.eye_ry = 0.74f; p.tilt_deg = 6.0f; p.inset = 0.08f;
    p.eye_y = 0.03f; p.gaze_y = 0.10f;
    p.iris_r = 0.175f; p.pupil_scale = 1.08f;
    p.upper_cover = 0.40f; p.lower_raise = 0.28f; p.lid_bow = 0.30f;
    return p;
}

// laughing (乐): eyes squeezed into an arc slit, jelly shake, pouch high.
EyeCompositor::Pose LaughingPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.82f; p.eye_ry = 0.68f; p.tilt_deg = 5.0f; p.inset = 0.09f;
    p.eye_y = 0.04f; p.gaze_y = 0.12f;
    p.iris_r = 0.17f; p.pupil_scale = 1.0f;
    p.upper_cover = 0.68f; p.lower_raise = 0.52f; p.lid_bow = 0.55f;
    return p;
}

// angry (怒): brows slammed down at the inner corner, pinpoint pupil,
// cross-glare at the user, vein popping.
EyeCompositor::Pose AngryPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.80f; p.eye_ry = 0.82f; p.tilt_deg = -5.0f; p.inset = 0.12f;
    p.eye_y = 0.07f; p.gaze_y = 0.08f; p.converge = 0.20f;
    p.iris_r = 0.155f; p.pupil_scale = 0.62f;
    p.upper_cover = 0.30f; p.lower_raise = 0.10f;
    p.lid_inner = 0.30f; p.lid_outer = -0.10f; p.lid_bow = -0.10f;
    return p;
}

// sad (哀): inner brows raised (classic inverted-V hood), outer corners
// droop, gaze down-and-away, wet lower pouch with a sliding tear.
EyeCompositor::Pose SadPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.74f; p.eye_ry = 0.88f; p.tilt_deg = 11.0f; p.inset = 0.05f;
    p.eye_y = 0.06f; p.gaze_y = 0.32f; p.converge = -0.30f;
    p.iris_r = 0.16f; p.pupil_scale = 0.88f;
    p.upper_cover = 0.30f; p.lower_raise = 0.22f;
    p.lid_inner = -0.20f; p.lid_outer = 0.12f; p.lid_bow = 0.05f;
    return p;
}

// thinking (思考): look up-and-away, head-tilt, one eye narrower.
EyeCompositor::Pose ThinkingPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.77f; p.eye_ry = 0.90f; p.tilt_deg = 13.0f; p.inset = 0.06f;
    p.eye_y = -0.02f; p.gaze_x = -0.42f; p.gaze_y = -0.30f; p.converge = 0.10f;
    p.iris_r = 0.165f; p.pupil_scale = 0.92f;
    p.upper_cover = 0.26f; p.lower_raise = 0.16f;
    p.lid_inner = -0.12f; p.lid_outer = 0.06f;
    p.squint_r = 0.78f;
    return p;
}

// surprised (惊): stretched tall, hood flung up, bulging, pinpoint pupil.
EyeCompositor::Pose SurprisedPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.80f; p.eye_ry = 0.97f; p.tilt_deg = 2.0f; p.inset = 0.07f;
    p.eye_y = -0.06f; p.gaze_y = -0.04f; p.converge = -0.06f;
    p.iris_r = 0.155f; p.pupil_scale = 0.55f;
    p.upper_cover = 0.02f; p.lower_raise = 0.05f; p.lid_bow = 0.0f;
    return p;
}

// relaxed / sleepy (困/放松): hood droops, gaze sinks, slow blink.
EyeCompositor::Pose RelaxedPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.78f; p.eye_ry = 0.80f; p.tilt_deg = 6.0f; p.inset = 0.06f;
    p.eye_y = 0.07f; p.gaze_y = 0.16f;
    p.iris_r = 0.155f; p.pupil_scale = 0.90f;
    p.upper_cover = 0.48f; p.lower_raise = 0.20f; p.lid_bow = 0.12f;
    return p;
}

// loving: big soft eyes, heart in the iris highlight, cross-gaze at the
// user, blush.
EyeCompositor::Pose LovingPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.79f; p.eye_ry = 0.92f; p.tilt_deg = 9.0f; p.inset = 0.09f;
    p.eye_y = 0.0f; p.gaze_y = 0.08f; p.converge = 0.22f;
    p.iris_r = 0.185f; p.pupil_scale = 1.35f;
    p.upper_cover = 0.32f; p.lower_raise = 0.25f; p.lid_bow = 0.22f;
    p.heart = 1.0f;
    return p;
}

// confused: one eye squints, other widens, spiral iris, sweat drop.
EyeCompositor::Pose ConfusedPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.79f; p.eye_ry = 0.91f; p.tilt_deg = 14.0f; p.inset = 0.07f;
    p.eye_y = 0.0f; p.gaze_y = 0.08f;
    p.iris_r = 0.165f; p.pupil_scale = 0.9f;
    p.upper_cover = 0.28f; p.lower_raise = 0.18f;
    p.lid_inner = -0.15f; p.lid_outer = 0.12f;
    p.squint_l = 0.68f; p.cover_add_r = 0.08f;
    p.spiral = 0.85f;
    return p;
}

// embarrassed (害羞): gaze aversion down, cross-eyed shy, heavy blush,
// nervous sweat.
EyeCompositor::Pose EmbarrassedPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.80f; p.eye_ry = 0.85f; p.tilt_deg = 11.0f; p.inset = 0.09f;
    p.eye_y = 0.05f; p.gaze_x = -0.25f; p.gaze_y = 0.35f; p.converge = 0.40f;
    p.iris_r = 0.165f; p.pupil_scale = 1.12f;
    p.upper_cover = 0.44f; p.lower_raise = 0.28f; p.lid_bow = 0.30f;
    p.squint_l = 0.85f; p.squint_r = 0.90f;
    return p;
}

// playful / wink: left eye winked shut, right wide, bouncy. Also used for
// smug/confident.
EyeCompositor::Pose PlayfulPose() {
    auto p = DefaultPose();
    p.eye_rx = 0.80f; p.eye_ry = 0.93f; p.tilt_deg = 8.0f; p.inset = 0.08f;
    p.eye_y = 0.0f; p.gaze_y = 0.06f; p.converge = 0.18f;
    p.iris_r = 0.17f; p.pupil_scale = 1.05f;
    p.upper_cover = 0.26f; p.lower_raise = 0.22f; p.lid_bow = 0.18f;
    p.squint_l = 0.22f; p.cover_add_l = 0.15f;
    return p;
}

// Index order must match EyeExpression.
const ExpressionDef kExpressionDefs[] = {
    // default
    {DefaultPose(), 0, 0, AttackCurve::kSmooth, 1.0f, true, 1.0f},
    // happy
    {HappyPose(), 2800, 200, AttackCurve::kSnapBack, 0.9f, true, 1.0f},
    // laughing
    {LaughingPose(), 1900, 130, AttackCurve::kSnapBack, 1.0f, false, 1.0f},
    // angry
    {AngryPose(), 2500, 110, AttackCurve::kSnapBack, 0.9f, true, 0.8f},
    // sad
    {SadPose(), 3500, 450, AttackCurve::kSlow, 0.9f, true, 1.25f},
    // thinking
    {ThinkingPose(), 3000, 260, AttackCurve::kSmooth, 0.85f, true, 1.2f},
    // surprised
    {SurprisedPose(), 1600, 85, AttackCurve::kSnapBack, 1.0f, false, 1.0f},
    // relaxed
    {RelaxedPose(), 4000, 420, AttackCurve::kSlow, 0.85f, true, 1.7f},
    // loving
    {LovingPose(), 3000, 220, AttackCurve::kSmooth, 0.9f, true, 1.1f},
    // confused
    {ConfusedPose(), 3000, 240, AttackCurve::kSmooth, 0.9f, true, 1.0f},
    // embarrassed
    {EmbarrassedPose(), 3200, 300, AttackCurve::kSmooth, 0.9f, true, 0.9f},
    // playful
    {PlayfulPose(), 2600, 150, AttackCurve::kSnapBack, 0.9f, true, 1.0f},
};

// --- Transition tuning knobs (strategies A/B/C, see below) -------------------
// A (current): instant snap - expressions cut in 1 rendered frame, like a
// blink. B (later): speed up the renderer, raise cadence to ~60ms, restore
// morph durations (set kSnapPoseCut=false, attack/fade below). C (later):
// stretch attack/fade to seconds for <=2px steps. All transition timing
// flows through these constants; frame periods live in dual_eye_display.cc.
constexpr bool kSnapPoseCut = true;  // A: bypass pose lag, cut in 1 frame
constexpr int kSnapAttackAnimMs = 110;  // A: ~1 rendered step (110-150ms cadence)
constexpr int64_t kFadeOutAnimMs = 60 * 1000;  // A: 1 step back to neutral
constexpr int64_t kExpressionFadeOutUs = kFadeOutAnimMs;

float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

float Lerp(float a, float b, float t) { return a + (b - a) * t; }

// Frame-rate independent exponential approach.
float Approach(float cur, float target, float rate_per_s, float dt) {
    // Snap the last sub-visible fraction exactly onto the target: without
    // this the exponential tail keeps flipping low float bits for seconds
    // after a transition, defeating the static-pose frame skip (boot
    // tremble: thinking->idle wander decay re-rendered every frame).
    if (fabsf(target - cur) < 1e-4f) {
        return target;
    }
    const float alpha = 1.0f - expf(-rate_per_s * dt);
    return cur + (target - cur) * alpha;
}

float SmoothStep(float t) {
    t = Clampf(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

float EaseOutBack(float t) {
    t = Clampf(t, 0.0f, 1.0f);
    const float c1 = 1.70158f;
    const float c3 = c1 + 1.0f;
    const float u = t - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

int RandomRange(int lo, int hi) {
    if (hi <= lo) {
        return lo;
    }
    return lo + (int)(esp_random() % (uint32_t)(hi - lo + 1));
}

// Triangular random in [-1, 1], biased towards 0.
float RandomTri() {
    float a = (float)RandomRange(0, 1000) / 1000.0f;
    float b = (float)RandomRange(0, 1000) / 1000.0f;
    return a + b - 1.0f;
}

EyeExpression ResolveExpression(const char* emotion) {
    if (emotion == nullptr) {
        return EyeExpression::kDefault;
    }
    if (strcmp(emotion, "happy") == 0 || strcmp(emotion, "喜") == 0 ||
        strcmp(emotion, "glad") == 0 || strcmp(emotion, "delighted") == 0 ||
        strcmp(emotion, "excited") == 0 || strcmp(emotion, "兴奋") == 0) {
        return EyeExpression::kHappy;
    }
    if (strcmp(emotion, "laughing") == 0 || strcmp(emotion, "乐") == 0 ||
        strcmp(emotion, "joy") == 0 || strcmp(emotion, "funny") == 0 ||
        strcmp(emotion, "silly") == 0 || strcmp(emotion, "delicious") == 0) {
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
    if (strcmp(emotion, "loving") == 0 || strcmp(emotion, "kissy") == 0 ||
        strcmp(emotion, "love") == 0 || strcmp(emotion, "喜欢") == 0 ||
        strcmp(emotion, "爱") == 0) {
        return EyeExpression::kLoving;
    }
    if (strcmp(emotion, "confused") == 0 || strcmp(emotion, "困惑") == 0 ||
        strcmp(emotion, "dizzy") == 0 || strcmp(emotion, "晕") == 0) {
        return EyeExpression::kConfused;
    }
    if (strcmp(emotion, "embarrassed") == 0 || strcmp(emotion, "shy") == 0 ||
        strcmp(emotion, "害羞") == 0 || strcmp(emotion, "尴尬") == 0) {
        return EyeExpression::kEmbarrassed;
    }
    if (strcmp(emotion, "winking") == 0 || strcmp(emotion, "wink") == 0 ||
        strcmp(emotion, "playful") == 0 || strcmp(emotion, "teasing") == 0 ||
        strcmp(emotion, "confident") == 0 || strcmp(emotion, "smug") == 0 ||
        strcmp(emotion, "调皮") == 0) {
        return EyeExpression::kPlayful;
    }
    // neutral / robot_2 / unknown -> default.
    return EyeExpression::kDefault;
}

const ExpressionDef& DefFor(EyeExpression expression) {
    return kExpressionDefs[static_cast<int>(expression)];
}

EyeCompositor::Pose LerpPose(const EyeCompositor::Pose& a, const EyeCompositor::Pose& b, float t) {
    EyeCompositor::Pose r;
    r.eye_rx = Lerp(a.eye_rx, b.eye_rx, t);
    r.eye_ry = Lerp(a.eye_ry, b.eye_ry, t);
    r.tilt_deg = Lerp(a.tilt_deg, b.tilt_deg, t);
    r.inset = Lerp(a.inset, b.inset, t);
    r.eye_y = Lerp(a.eye_y, b.eye_y, t);
    r.gaze_x = Lerp(a.gaze_x, b.gaze_x, t);
    r.gaze_y = Lerp(a.gaze_y, b.gaze_y, t);
    r.converge = Lerp(a.converge, b.converge, t);
    r.iris_r = Lerp(a.iris_r, b.iris_r, t);
    r.pupil_scale = Lerp(a.pupil_scale, b.pupil_scale, t);
    r.upper_cover = Lerp(a.upper_cover, b.upper_cover, t);
    r.lower_raise = Lerp(a.lower_raise, b.lower_raise, t);
    r.lid_inner = Lerp(a.lid_inner, b.lid_inner, t);
    r.lid_outer = Lerp(a.lid_outer, b.lid_outer, t);
    r.lid_bow = Lerp(a.lid_bow, b.lid_bow, t);
    r.squint_l = Lerp(a.squint_l, b.squint_l, t);
    r.squint_r = Lerp(a.squint_r, b.squint_r, t);
    r.cover_add_l = Lerp(a.cover_add_l, b.cover_add_l, t);
    r.cover_add_r = Lerp(a.cover_add_r, b.cover_add_r, t);
    r.tear = Lerp(a.tear, b.tear, t);
    r.sweat = Lerp(a.sweat, b.sweat, t);
    r.blush = Lerp(a.blush, b.blush, t);
    r.heart = Lerp(a.heart, b.heart, t);
    r.spiral = Lerp(a.spiral, b.spiral, t);
    r.vein = Lerp(a.vein, b.vein, t);
    return r;
}

EyeCompositor::Pose SmoothPose(const EyeCompositor::Pose& cur, const EyeCompositor::Pose& target,
                               float dt) {
    EyeCompositor::Pose r = cur;
    // Rates sized for snap arrivals: at 110-150ms steps these approach
    // ~65-80% of the remaining distance per frame, so a pose change lands
    // in 2-3 frames (blink-like pop) instead of crawling for 10+ frames
    // (which strobed). Slow approaches were tried (5.5-6/s) and read worse.
    const float kShape = 9.0f;
    const float kGaze = 10.0f;
    const float kLid = 10.0f;
    const float kSlow = 5.0f;
    r.eye_rx = Approach(cur.eye_rx, target.eye_rx, kShape, dt);
    r.eye_ry = Approach(cur.eye_ry, target.eye_ry, kShape, dt);
    r.tilt_deg = Approach(cur.tilt_deg, target.tilt_deg, kShape, dt);
    r.inset = Approach(cur.inset, target.inset, kShape, dt);
    r.eye_y = Approach(cur.eye_y, target.eye_y, kShape, dt);
    r.gaze_x = Approach(cur.gaze_x, target.gaze_x, kGaze, dt);
    r.gaze_y = Approach(cur.gaze_y, target.gaze_y, kGaze, dt);
    r.converge = Approach(cur.converge, target.converge, kGaze, dt);
    r.iris_r = Approach(cur.iris_r, target.iris_r, 8.0f, dt);
    r.pupil_scale = Approach(cur.pupil_scale, target.pupil_scale, 8.0f, dt);
    r.upper_cover = Approach(cur.upper_cover, target.upper_cover, kLid, dt);
    r.lower_raise = Approach(cur.lower_raise, target.lower_raise, kLid, dt);
    r.lid_inner = Approach(cur.lid_inner, target.lid_inner, kLid, dt);
    r.lid_outer = Approach(cur.lid_outer, target.lid_outer, kLid, dt);
    r.lid_bow = Approach(cur.lid_bow, target.lid_bow, kLid, dt);
    r.squint_l = Approach(cur.squint_l, target.squint_l, kLid, dt);
    r.squint_r = Approach(cur.squint_r, target.squint_r, kLid, dt);
    r.cover_add_l = Approach(cur.cover_add_l, target.cover_add_l, kLid, dt);
    r.cover_add_r = Approach(cur.cover_add_r, target.cover_add_r, kLid, dt);
    r.tear = Approach(cur.tear, target.tear, kSlow, dt);
    r.sweat = Approach(cur.sweat, target.sweat, kSlow, dt);
    r.blush = Approach(cur.blush, target.blush, kSlow, dt);
    r.heart = Approach(cur.heart, target.heart, kSlow, dt);
    r.spiral = Approach(cur.spiral, target.spiral, kSlow, dt);
    r.vein = Approach(cur.vein, target.vein, kSlow, dt);
    return r;
}

}  // namespace

EyeCompositor::EyeCompositor(int width, int height)
    : width_(width), height_(height), style_(EyeStyleDefault()) {
    for (int i = 0; i < 256; ++i) {
        const float uu = -1.0f + 2.0f * (float)i / 255.0f;
        const float a = sqrtf(fmaxf(1.0f - uu * uu, 0.0f));
        oval_a_lut_[i] = a;
        taper_lut_[i] = powf(a, 0.75f);
    }
    RefreshSkinLuts();
}

void EyeCompositor::RefreshSkinLuts() {
    const uint16_t skin = style_->eyelid;
    const uint16_t skin_dark = Blend(skin, style_->background, 0.55f);
    for (int i = 0; i < 64; ++i) {
        const float t = (float)i / 63.0f;
        const uint16_t base = Blend(skin_dark, skin, t);
        skin_lut_[i] = base;
        skin_lut_hood_[i] = Blend(base, skin, 0.18f);
        for (int e = 0; e < 8; ++e) {
            skin_lut_edge_[e][i] = Blend(base, skin_dark, (float)e / 7.0f * 0.30f);
        }
    }
}

void EyeCompositor::SetStyle(const EyeStyle* style) {
    if (style != nullptr && style != style_) {
        style_ = style;
        RefreshSkinLuts();
    }
}

void EyeCompositor::SetGaze(float x, float y) {
    manual_gaze_x_ = Clampf(x, -1.0f, 1.0f);
    manual_gaze_y_ = Clampf(y, -1.0f, 1.0f);
    gaze_override_ = true;
}

void EyeCompositor::SetGazeAngle(float degrees) {
    SetGaze(Clampf(degrees / 90.0f, -1.0f, 1.0f), manual_gaze_y_);
}

void EyeCompositor::SetGazeRaw(int x, int y) {
    SetGaze((x - 512) / 512.0f, (y - 512) / 512.0f);
}

void EyeCompositor::SetBlinkEnabled(bool enabled) { blink_enabled_ = enabled; }

void EyeCompositor::SetFrozen(bool frozen) {
    frozen_ = frozen;
    if (frozen_) {
        // Force eyes open and still: a mid-blink freeze frame must not
        // hold a half-closed eye for the whole utterance.
        blink_start_us_ = -1;
        blink_gap_us_ = -1;
        blink_factor_[0] = blink_factor_[1] = 1.0f;
        wander_x_ = wander_y_ = 0.0f;
        wander_tx_ = wander_ty_ = 0.0f;
    } else if (last_tick_us_ > 0) {
        // On unfreeze, don't let the long-queued blink fire on top of the
        // restore pose cut (overlapping motions read as jitter).
        next_blink_us_ = last_tick_us_ + 800 * 1000;
    }
}

void EyeCompositor::SetIrisScale(float scale) {
    manual_iris_scale_ = Clampf(scale, 0.6f, 1.4f);
    iris_override_ = true;
}

void EyeCompositor::SetMode(EyeMode mode) {
    if (mode_ == mode) {
        return;
    }
    mode_ = mode;
    mode_start_us_ = last_tick_us_;
    if (mode_ == EyeMode::kIdle || mode_ == EyeMode::kListening) {
        // Do not carry a speaking/thinking saccade target into a quiet mode.
        // Audio freeze zeroes the current wander, but an overdue saccade can
        // still schedule a new speaking target before unfreeze; if that target
        // survives the transition, listening eyes drift sideways on resume.
        wander_x_ = wander_y_ = 0.0f;
        wander_tx_ = wander_ty_ = 0.0f;
    }
    // A mode change is a hard reset of manual overrides (previous behaviour).
    gaze_override_ = false;
    iris_override_ = false;

    static const char* const kModeNames[] = {"idle", "listening", "thinking", "speaking"};
    ESP_LOGI(TAG, "Eye mode -> %s", kModeNames[static_cast<int>(mode_)]);
}

void EyeCompositor::ApplyExpression(EyeExpression expression, int duration_ms, float intensity) {
    // Snapshot the smoothed pose so switching directly from one expression
    // to the next crossfades instead of dipping through neutral.
    from_pose_ = cur_;
    has_from_pose_ = true;

    expression_ = expression;
    expr_elapsed_us_ = 0;
    // Negative intensity means "not specified": fall back to the preset's
    // own default strength (the protocol path uses this when the server
    // sends only an emotion name).
    expression_intensity_ =
        intensity < 0.0f ? DefFor(expression).intensity : Clampf(intensity, 0.0f, 1.0f);
    releasing_ = false;

    if (expression != EyeExpression::kDefault && duration_ms <= 0) {
        // Server-driven emotions may arrive without a duration (0 = "use
        // your default" per protocol). Previously that made the timed
        // envelope never start and the emotion silently never display
        // (observed: sad in conversation showed nothing while MCP tests
        // with explicit durations worked).
        duration_ms = DefFor(expression).duration_ms;
    }
    if (expression == EyeExpression::kDefault) {
        expression_start_us_ = -1;
        expression_duration_us_ = 0;
        releasing_ = expression_blend_ > 0.0f;
    } else {
        expression_start_us_ = last_tick_us_ == 0 ? -1 : last_tick_us_;
        expression_duration_us_ = (int64_t)duration_ms * 1000LL;
    }

    static const char* const kExpressionNames[] = {
        "default", "happy(喜)",     "laughing(乐)", "angry(怒)",        "sad(哀)",
        "thinking(思考)", "surprised(惊)", "relaxed(困/放松)", "loving(爱)",  "confused(困惑)",
        "embarrassed(害羞)", "playful(调皮)"};
    ESP_LOGI(TAG, "Eye expression -> %s (%d ms, intensity %.2f)",
             kExpressionNames[static_cast<int>(expression)],
             expression == EyeExpression::kDefault ? 0 : duration_ms,
             (double)expression_intensity_);
}

bool EyeCompositor::ApplyEmotion(const char* emotion) {
    const EyeExpression expr = ResolveExpression(emotion);
    return ApplyEmotion(emotion, DefFor(expr).duration_ms, DefFor(expr).intensity);
}

bool EyeCompositor::ApplyEmotion(const char* emotion, int duration_ms) {
    const EyeExpression expr = ResolveExpression(emotion);
    return ApplyEmotion(emotion, duration_ms, DefFor(expr).intensity);
}

bool EyeCompositor::ApplyEmotion(const char* emotion, int duration_ms, float intensity) {
    if (emotion == nullptr) {
        return false;
    }
    ApplyExpression(ResolveExpression(emotion), duration_ms, intensity);
    return true;
}

void EyeCompositor::ScheduleNextSaccade(int64_t now_us) {
    // Off in idle/listening by design. Every toned-down variant (amp 0.55
    // fast snap, then 0.20, then 0.07 slow drift) still read as left-right
    // trembling on the physical panels when the robot is otherwise still,
    // so idle eyes now hold perfectly still; only speaking/thinking modes
    // and expression animations move the gaze. Blink remains (it is life,
    // not tremble: a brief full closure every few seconds).
    float amp_x = 0.0f;
    float amp_y = 0.0f;
    int lo_ms = 3000;
    int hi_ms = 7000;
    switch (mode_) {
        case EyeMode::kListening:
            break;
        case EyeMode::kSpeaking:
            amp_x = 0.10f; amp_y = 0.06f; lo_ms = 1600; hi_ms = 3200;
            break;
        case EyeMode::kThinking:
            amp_x = 0.08f; amp_y = 0.05f; lo_ms = 2200; hi_ms = 4500;
            break;
        case EyeMode::kIdle:
            break;
    }
    if (expression_ == EyeExpression::kRelaxed && expression_blend_ > 0.5f) {
        amp_x = 0.0f; amp_y = 0.0f; lo_ms = 3500; hi_ms = 7000;
    }
    wander_tx_ = RandomTri() * amp_x;
    wander_ty_ = RandomTri() * amp_y;
    next_saccade_us_ = now_us + RandomRange(lo_ms, hi_ms) * 1000LL;
}

void EyeCompositor::ScheduleNextBlink(int64_t now_us) {
    int lo = 2500;
    int hi = 6000;
    switch (mode_) {
        case EyeMode::kSpeaking:
            lo = 1300; hi = 2600;
            break;
        case EyeMode::kListening:
            lo = 2900; hi = 6200;
            break;
        case EyeMode::kThinking:
            lo = 1900; hi = 4200;
            break;
        case EyeMode::kIdle:
            break;
    }
    if (expression_ == EyeExpression::kRelaxed && expression_blend_ > 0.5f) {
        lo = 3800; hi = 6800;
    }
    next_blink_us_ = now_us + RandomRange(lo, hi) * 1000LL;
}

void EyeCompositor::Tick(int64_t now_us) {
    if (last_tick_us_ == 0) {
        last_tick_us_ = now_us;
        next_blink_us_ = now_us + RandomRange(1300, 3200) * 1000LL;
        next_saccade_us_ = now_us + RandomRange(4000, 7000) * 1000LL;
        mode_start_us_ = now_us;
    }
    if (expression_start_us_ < 0 && expression_duration_us_ > 0 && last_tick_us_ != 0) {
        // ApplyExpression happened before the first Tick: start the clock now.
        expression_start_us_ = now_us;
    }
    // Clamp dt at 175 ms ~= the slowest animated frame period (dual
    // 150ms, see DualEyeDisplay): CPU contention spikes (AFE bursts, boot) stretch
    // individual wall intervals to 300ms+, and unclamped every animation
    // phase would jump by the full gap. Clamping turns a spike frame into
    // brief slow motion instead of a phase teleport. In steady state Tick
    // intervals are the uniform period anyway.
    const float dt = Clampf((now_us - last_tick_us_) / 1000000.0f, 0.0f, 0.175f);
    last_tick_us_ = now_us;
    anim_t_ += dt;
    // Snapshot expression activity before the envelope mutates it this
    // Tick (fade/release completion clears start/releasing in-place).
    // Used by the strategy-A pose cut below to tell expression transitions
    // apart from mode-only pose changes, which must stay smoothed.
    const bool was_expr_active = releasing_ || expression_start_us_ >= 0;

    // Thinking mode is entered from transient statuses (boot connecting,
    // STT hook) with no guaranteed follow-up SetStatus to leave it: the
    // STT hook's thinking pose otherwise sticks indefinitely (observed
    // 15s of wandering thinking stare during a listening wait). Revert
    // to listening after 6s; real state transitions re-set mode anyway.
    if (mode_ == EyeMode::kThinking && now_us - mode_start_us_ > 6000 * 1000LL) {
        mode_ = EyeMode::kListening;
        mode_start_us_ = now_us;
    }

    // --- expression envelope (attack / hold / release) ---------------------
    const ExpressionDef& def = DefFor(expression_);
    if (releasing_) {
        expression_blend_ -= dt / (kExpressionFadeOutUs / 1000000.0f);
        if (expression_blend_ <= 0.0f) {
            expression_blend_ = 0.0f;
            releasing_ = false;
            expression_ = EyeExpression::kDefault;
            has_from_pose_ = false;
        }
    } else if (expression_start_us_ >= 0 && expression_duration_us_ > 0) {
        // Envelope on the clamped accumulated clock: attack/fade phases
        // get >=3 increments of at most 120ms each regardless of wall gaps,
        // instead of completing in a single 170-300ms frame (pose flip).
        // Duration stretches in wall time under load - intentional.
        expr_elapsed_us_ += (int64_t)(dt * 1000000.0f);
        const int64_t elapsed = expr_elapsed_us_;
        // Strategy A: attack is ~1 rendered step (kSnapAttackAnimMs), so
        // the first post-trigger frame already lands at full blend and
        // the pose cut below jumps straight to the target pose. Slow
        // morphs strobe at 110-150ms steps (confirmed on hardware);
        // 1-frame pops read like blinks. B/C later: kSnapPoseCut=false
        // restores morph attacks (minimums below).
        const int min_attack_ms = def.attack == AttackCurve::kSnapBack ? 660 : 990;
        const int64_t attack_us =
            (int64_t)(kSnapPoseCut ? kSnapAttackAnimMs
                                   : (def.attack_ms < min_attack_ms ? min_attack_ms
                                                                     : def.attack_ms)) *
            1000LL;
        if (elapsed < attack_us) {
            const float p = (float)elapsed / (float)attack_us;
            expression_blend_ = def.attack == AttackCurve::kSnapBack ? EaseOutBack(p)
                                : def.attack == AttackCurve::kSlow    ? SmoothStep(p)
                                                                      : p * p * (3.0f - 2.0f * p);
        } else if (elapsed < expression_duration_us_) {
            expression_blend_ = 1.0f;
        } else if (elapsed < expression_duration_us_ + kExpressionFadeOutUs) {
            const float p =
                (float)(elapsed - expression_duration_us_) / (float)kExpressionFadeOutUs;
            expression_blend_ = 1.0f - SmoothStep(p);
        } else {
            expression_blend_ = 0.0f;
            expression_start_us_ = -1;
            // Clear the duration too: Tick() restarts the clock whenever
            // start<0 && duration>0 (the apply-before-first-Tick case), so
            // leaving it set re-armed the finished expression forever -
            // observed as expr=default blend=1.00 cycling every
            // duration+fade after any timed expression ended.
            expression_duration_us_ = 0;
            expression_ = EyeExpression::kDefault;
            has_from_pose_ = false;
        }
    }
    const float blend = expression_blend_ * expression_intensity_;

    // --- base pose from mode (or manual override, reserved for DOA) --------
    Pose base = DefaultPose();
    switch (mode_) {
        case EyeMode::kIdle:
            base.upper_cover = 0.18f;
            base.lower_raise = 0.14f;
            break;
        case EyeMode::kListening:
            base.eye_rx = 0.76f; base.eye_ry = 0.96f; base.inset = 0.08f;
            base.upper_cover = 0.10f; base.lower_raise = 0.09f;
            base.gaze_y = 0.06f;
            break;
        case EyeMode::kThinking:
            base.eye_ry = 0.90f; base.tilt_deg = 8.0f;
            base.upper_cover = 0.26f; base.gaze_x = -0.40f; base.gaze_y = -0.35f;
            base.squint_r = 0.82f;
            break;
        case EyeMode::kSpeaking:
            base.upper_cover = 0.24f; base.lower_raise = 0.18f; base.eye_y = 0.02f;
            break;
    }
    if (gaze_override_) {
        base.gaze_x = manual_gaze_x_;
        base.gaze_y = manual_gaze_y_;
    }
    if (iris_override_) {
        base.iris_r = DefaultPose().iris_r * manual_iris_scale_;
    }

    Pose target = LerpPose(base, def.pose, Clampf(blend, 0.0f, 1.15f));

    // Crossfade from the pose at ApplyExpression time over the attack window.
    // (Skipped under strategy A: the pose cuts directly.)
    if (!kSnapPoseCut && has_from_pose_ && expression_start_us_ >= 0) {
        const int64_t elapsed = expr_elapsed_us_;
        const int min_cross_ms = def.attack == AttackCurve::kSnapBack ? 660 : 990;
        const int64_t cross_us =
            (int64_t)(def.attack_ms < min_cross_ms ? min_cross_ms : def.attack_ms) * 1000LL;
        const float p = SmoothStep((float)elapsed / (float)cross_us);
        if (p < 1.0f) {
            target = LerpPose(from_pose_, target, p);
        } else {
            has_from_pose_ = false;
        }
    }

    // Strategy A pose cut: at blend endpoints (arrival complete, or back
    // at neutral) jump cur_ straight to target. SmoothPose lag would
    // otherwise trail the cut over 2-3 crawling frames - the strobing the
    // user reports. Mid-attack/fade samples (blend strictly between)
    // still smooth normally; with 1-step attack/fade there are none.
    // Restricted to expression transitions (was_expr_active): mode-only
    // pose changes (listening/speaking/thinking base swaps during
    // conversation) must morph smoothly - cutting those every state
    // change read as deformation in conversation while MCP tests (mode
    // constant) were fine.
    // Mode changes cut too: a speaking->listening restore otherwise morphs
    // over ~4 frames (each stretched by AFE load in listening) and reads
    // as jitter exactly while "recovering to normal" (user-reported).
    // Pose deltas between modes are small, so a 1-frame glance shift is
    // less visible than the morph crawl.
    const bool mode_changed = mode_ != last_mode_for_cut_;
    last_mode_for_cut_ = mode_;
    const bool snap_cut = kSnapPoseCut &&
                          (frozen_ || mode_changed ||
                           (was_expr_active && !releasing_ &&
                            (blend >= 0.999f || blend <= 0.001f)));
    cur_ = snap_cut ? target : SmoothPose(cur_, target, dt);
    side_pose_[0] = cur_;
    side_pose_[1] = cur_;

    // --- saccades ------------------------------------------------------------
    if (now_us >= next_saccade_us_) {
        ScheduleNextSaccade(now_us);
    }
    const bool frozen = expression_ == EyeExpression::kSurprised && blend > 0.3f;
    const float wander_rate = frozen ? 2.0f : 3.5f;
    const float wtx = frozen ? 0.0f : wander_tx_;
    const float wty = frozen ? 0.0f : wander_ty_;
    wander_x_ = Approach(wander_x_, wtx, wander_rate, dt);
    wander_y_ = Approach(wander_y_, wty, wander_rate, dt);
    if (frozen_) {
        wander_x_ = wander_y_ = 0.0f;  // no gaze drift while audio plays
    }
    const float wander_scale = 1.0f - 0.72f * Clampf(blend, 0.0f, 1.0f);
    side_pose_[0].gaze_x += wander_x_ * wander_scale;
    side_pose_[0].gaze_y += wander_y_ * wander_scale;
    side_pose_[1].gaze_x += wander_x_ * wander_scale;
    side_pose_[1].gaze_y += wander_y_ * wander_scale;

    // --- accessory phases ------------------------------------------------------
    // Tear/sweat/blush/vein overlays were removed at user request (they read
    // as flickering decals at this frame rate); only in-iris accessories
    // remain. Spiral rotation slowed (2.6/s aliased into shimmer at dual
    // cadence).
    // Spiral rotation frozen (was 0.4/s): at the 150ms dual-render step
    // the pattern turned ~21deg/frame and strobed as flicker on hardware
    // (user-confirmed). The static spiral pattern carries "confused"
    // just as well; keep spiral_phase_ at its initial 0.
    heart_pulse_ = 0.8f;  // static (was a pulse; motion reads as shimmer at 170ms steps)

    // --- blink state machine ---------------------------------------------------
    const bool blink_allowed =
        blink_enabled_ && (blend < 0.5f || def.blink_allowed);
    const float speed = blend > 0.5f ? def.blink_speed : 1.0f;
    const int64_t close_us = (int64_t)(kBlinkCloseUs * speed);
    const int64_t hold_us = (int64_t)(kBlinkHoldUs * speed);
    const int64_t open_us = (int64_t)(kBlinkOpenUs * speed);
    blink_factor_[0] = blink_factor_[1] = 1.0f;

    if (frozen_) {
        // Held open while audio plays; blink clock resumes on unfreeze
        // (next_blink_us_ stays in the past, so a blink fires promptly).
        blink_start_us_ = -1;
        blink_gap_us_ = -1;
    } else if (blink_start_us_ >= 0) {
        // Progress from clamped accumulated dt, not wall time: under CPU
        // contention a 300 ms frame gap must not teleport the lid from
        // open to shut (that snap is the post-blink sway users reported).
        const int64_t step_us = (int64_t)(dt * 1000000.0f);
        float f = 1.0f;
        if (blink_gap_us_ >= 0) {
            blink_gap_us_ += step_us;
            if (blink_gap_us_ >= 170 * 1000) {
                blink_gap_us_ = -1;
                blink_elapsed_us_ = 0;
                blink_duration_us_ = close_us + hold_us + open_us;
            }
        } else {
            blink_elapsed_us_ += step_us;
            const int64_t elapsed = blink_elapsed_us_;
            if (elapsed >= blink_duration_us_) {
                if (blink_double_) {
                    blink_double_ = false;
                    blink_gap_us_ = 0;
                    blink_duration_us_ = close_us + hold_us + open_us;
                    ScheduleNextBlink(now_us + blink_duration_us_ + 170 * 1000);
                } else {
                    blink_start_us_ = -1;
                }
            } else if (elapsed < close_us) {
                const float p = (float)elapsed / (float)close_us;
                f = 1.0f - SmoothStep(p);
            } else if (elapsed < close_us + hold_us) {
                f = 0.0f;
            } else {
                const float p = (float)(elapsed - close_us - hold_us) / (float)open_us;
                f = SmoothStep(p);
            }
        }
        if (blink_mask_ & 1) blink_factor_[0] = f;
        if (blink_mask_ & 2) blink_factor_[1] = f;
    } else if (blink_allowed && now_us >= next_blink_us_) {
        blink_start_us_ = now_us;
        blink_elapsed_us_ = 0;
        blink_gap_us_ = -1;
        blink_duration_us_ = close_us + hold_us + open_us;
        // Always both eyes. Single-eye blinks (kept for variety at true
        // 16 fps) read as twitching at the ~10 fps animated cadence, and
        // they force the slow dual-render path, making sampling even
        // coarser. Double blinks keep the variation.
        blink_mask_ = 3;
        // At the current 100~150 ms render cadence a second blink is sampled
        // as close -> open -> close across only a few frames. That looks like
        // a left/right twitch or eye shake, especially after TTS resumes.
        // Keep one monotonic blink event; the old 18% double-blink variation
        // is not temporally resolvable on these panels.
        blink_double_ = false;
        ScheduleNextBlink(now_us);
    }
    openness_ = 0.5f * (blink_factor_[0] + blink_factor_[1]);
}

void EyeCompositor::DebugState(char* buf, size_t len) const {
    static const char* const kModeNames[] = {"idle", "listening", "thinking", "speaking"};
    static const char* const kExprNames[] = {"default", "happy",   "laughing", "angry",
                                             "sad",     "thinking", "surprised", "relaxed",
                                             "loving",  "confused", "embarrassed", "playful"};
    snprintf(buf, len, "mode=%s expr=%s blend=%.2f gaze=(%.3f,%.3f) wander=(%.3f,%.3f) blink=(%.2f,%.2f)",
             kModeNames[static_cast<int>(mode_)],
             kExprNames[static_cast<int>(expression_)], (double)expression_blend_,
             (double)side_pose_[0].gaze_x, (double)side_pose_[0].gaze_y,
             (double)wander_x_, (double)wander_y_,
             (double)blink_factor_[0], (double)blink_factor_[1]);
}

bool EyeCompositor::CanCacheBlink() const {
    return !frozen_ && expression_ == EyeExpression::kDefault && !releasing_ &&
           expression_blend_ == 0.0f &&
           (mode_ == EyeMode::kIdle || mode_ == EyeMode::kListening);
}

void EyeCompositor::DeferBlink(int64_t now_us) {
    if (!IsBlinking()) next_blink_us_ = now_us + 200000;
}

void EyeCompositor::RenderBlinkFrame(uint16_t* out, EyeSide side, float openness) {
    const float saved[2] = {blink_factor_[0], blink_factor_[1]};
    blink_factor_[0] = blink_factor_[1] = Clampf(openness, 0.0f, 1.0f);
    RenderEye(out, side, true);
    blink_factor_[0] = saved[0];
    blink_factor_[1] = saved[1];
}

uint64_t EyeCompositor::PoseFingerprint(bool include_blink) const {
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](const void* data, size_t len) {
        const uint8_t* p = (const uint8_t*)data;
        for (size_t i = 0; i < len; ++i) {
            h ^= (uint64_t)p[i];
            h *= 1099511628211ULL;
        }
    };
    // Quantise floats to 1/1024 units before hashing: exponential-approach
    // tails (and sin-based micro animation) change low bits long after the
    // change became sub-pixel (<0.12 px on a 240 panel). Raw-bit hashing
    // treats those as pose changes and re-renders every frame; quantised
    // hashing only re-renders visible changes.
    auto mix_quantised = [&mix](float v) {
        const int32_t q = (int32_t)lroundf(v * 1024.0f);
        mix(&q, sizeof(q));
    };
    auto mix_pose = [&mix_quantised](const Pose& p) {
        mix_quantised(p.eye_rx);
        mix_quantised(p.eye_ry);
        mix_quantised(p.tilt_deg);
        mix_quantised(p.inset);
        mix_quantised(p.eye_y);
        mix_quantised(p.gaze_x);
        mix_quantised(p.gaze_y);
        mix_quantised(p.converge);
        mix_quantised(p.iris_r);
        mix_quantised(p.pupil_scale);
        mix_quantised(p.upper_cover);
        mix_quantised(p.lower_raise);
        mix_quantised(p.lid_inner);
        mix_quantised(p.lid_outer);
        mix_quantised(p.lid_bow);
        mix_quantised(p.squint_l);
        mix_quantised(p.squint_r);
        mix_quantised(p.cover_add_l);
        mix_quantised(p.cover_add_r);
        mix_quantised(p.tear);
        mix_quantised(p.sweat);
        mix_quantised(p.blush);
        mix_quantised(p.heart);
        mix_quantised(p.spiral);
        mix_quantised(p.vein);
    };
    mix_pose(side_pose_[0]);
    mix_pose(side_pose_[1]);
    if (include_blink) {
        for (float f : blink_factor_) mix_quantised(f);
    }
    for (float f : tear_phase_) mix_quantised(f);
    for (float f : sweat_phase_) mix_quantised(f);
    // Pulses/phases only matter while their accessory is visible; mixing
    // always-running pulse clocks would defeat the skip in standby.
    if (side_pose_[0].heart > 0.01f) {
        mix(&heart_pulse_, sizeof(heart_pulse_));
    }
    if (side_pose_[0].vein > 0.01f) {
        mix(&vein_pulse_, sizeof(vein_pulse_));
    }
    if (side_pose_[0].spiral > 0.01f) {
        mix(&spiral_phase_, sizeof(spiral_phase_));
    }
    mix(&style_, sizeof(style_));
    return h;
}

bool EyeCompositor::EyesSymmetric() const {
    if (blink_factor_[0] != blink_factor_[1]) {
        return false;
    }
    const Pose& a = side_pose_[0];
    const Pose& b = side_pose_[1];
    if (memcmp(&a, &b, sizeof(Pose)) != 0) {
        return false;
    }
    // Per-eye lid fields live inside the shared Pose (both side_pose copies
    // hold both values); the mirror path is only valid when they agree
    // across sides, otherwise the mirrored eye inherits the other eye's
    // squint/wink (thinking/confused/playful poses).
    if (a.squint_l != a.squint_r || a.cover_add_l != a.cover_add_r) {
        return false;
    }
    // Tear/sweat animation phases are per-eye; only matters when visible.
    if (a.tear > 0.01f && tear_phase_[0] != tear_phase_[1]) {
        return false;
    }
    if (a.sweat > 0.01f && sweat_phase_[0] != sweat_phase_[1]) {
        return false;
    }
    return true;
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

void EyeCompositor::Render(uint16_t* out) { RenderEye(out, EyeSide::kLeft); }

EyeCompositor::EyeGeom EyeCompositor::BuildGeom(EyeSide side) const {
    EyeGeom g;
    const bool is_left = side == EyeSide::kLeft;
    const int side_idx = is_left ? 0 : 1;
    const Pose& p = side_pose_[side_idx];
    // +1 for the left eye (its nose side is +x), -1 for the right eye.
    const float nose_sign = is_left ? 1.0f : -1.0f;


    // --- per-eye effective geometry -------------------------------------------
    const float openness = Clampf(is_left ? p.squint_l : p.squint_r, 0.05f, 1.2f) *
                           blink_factor_[side_idx];
    const float cover_add = is_left ? p.cover_add_l : p.cover_add_r;
    const float upper_cover = Clampf(p.upper_cover + cover_add, 0.0f, 0.95f);
    const float lower_raise = Clampf(p.lower_raise, 0.0f, 0.92f);
    // Blink / squint / wink closing is applied per-pixel below by walking
    // both lid lines towards a meeting line (a squint keeps a slit, a full
    // blink or wink closes completely). The 0.65 power makes a posed wink
    // (openness ~0.22) actually shut instead of leaving a 1cm slit.
    const float close_amt = powf(1.0f - Clampf(openness, 0.0f, 1.0f), 0.65f);
    // Lid meeting gap is frame-constant; hoisted from the per-pixel loop.
    const float gap_t = SmoothStep(Clampf((openness - 0.25f) / 0.30f, 0.0f, 1.0f));
    const float gap = Lerp(-0.06f, 0.07f, gap_t);

    const float rx = Clampf(p.eye_rx, 0.20f, 0.96f);
    const float ry = Clampf(p.eye_ry, 0.28f, 0.99f);
    const float inv_rx = 1.0f / rx;
    const float inv_ry = 1.0f / ry;
    const float tilt = p.tilt_deg * kPi / 180.0f;
    const float cos_t = cosf(tilt);
    const float sin_t = nose_sign * sinf(tilt);
    const float ex = nose_sign * Clampf(p.inset, -0.25f, 0.30f);
    const float ey = Clampf(p.eye_y, -0.30f, 0.35f);

    // Iris centre: gaze travel limited to the oval, plus convergence.
    const float max_gx = fmaxf(rx - p.iris_r * 0.95f, 0.02f);
    const float max_gy = fmaxf(ry - p.iris_r * 0.95f, 0.02f);
    float iris_cx = ex + Clampf(p.gaze_x, -1.0f, 1.0f) * max_gx * 0.95f +
                    nose_sign * Clampf(p.converge, -0.8f, 0.8f) * rx * 0.30f;
    float iris_cy = ey + Clampf(p.gaze_y, -1.0f, 1.0f) * max_gy * 0.85f;
    {
        // Keep the iris centre inside the oval even when tilted.
        const float ox = iris_cx - ex;
        const float oy = iris_cy - ey;
        const float rot_x = cos_t * ox + sin_t * oy;
        const float rot_y = -sin_t * ox + cos_t * oy;
        const float q = (rot_x / rx) * (rot_x / rx) + (rot_y / ry) * (rot_y / ry);
        if (q > 0.50f) {
            const float s = sqrtf(0.50f / q);
            iris_cx = ex + ox * s;
            iris_cy = ey + oy * s;
        }
    }
    const float iris_r =
        Clampf(p.iris_r, 0.08f, 0.32f) * (iris_override_ ? manual_iris_scale_ : 1.0f);
    float pupil_r = iris_r * 0.44f * Clampf(p.pupil_scale, 0.3f, 1.6f);
    if (pupil_r > iris_r * 0.88f) {
        pupil_r = iris_r * 0.88f;
    }
    const bool draw_highlight = openness > 0.30f;

    // Accessory anchors (screen space).
    const float blush_cx = ex - nose_sign * rx * 0.92f;
    const float blush_cy = ey + ry * 0.92f;
    const float tear_x = ex - nose_sign * rx * 0.88f;
    const float tear_y = ey + ry * (0.35f + 0.60f * tear_phase_[side_idx]);
    const float tear_alpha = p.tear * sinf(Clampf(tear_phase_[side_idx], 0.0f, 1.0f) * kPi);
    const float sweat_x = ex - nose_sign * rx * 0.95f;
    const float sweat_y = ey - ry * 0.95f + (ry * 1.45f) * sweat_phase_[side_idx];
    const float sweat_alpha = p.sweat * sinf(Clampf(sweat_phase_[side_idx], 0.0f, 1.0f) * kPi);
    const float vein_cx = ex + nose_sign * rx * 0.88f;
    const float vein_cy = ey - ry * 0.88f;
    const float vein_r = (0.13f + 0.03f * vein_pulse_) * p.vein;

    const uint16_t skin = style_->eyelid;
    const uint16_t skin_dark = Blend(skin, style_->background, 0.55f);
    const uint16_t crease = Blend(skin, style_->sclera_edge, 0.45f);
    const uint16_t pouch_hi = Blend(skin, style_->sclera_edge, 0.30f);
    const uint16_t blush_color = Blend(style_->iris_inner, style_->highlight, 0.25f);
    // Warm blush that reads on every skin, biased by the iris colour.
    const uint16_t blush_warm =
        (uint16_t)(((uint16_t)30 << 11) | ((uint16_t)9 << 5) | (uint16_t)12);
    const uint16_t blush_final = Blend(blush_color, blush_warm, 0.55f);
    const uint16_t vein_color = (uint16_t)(((uint16_t)20 << 11) | ((uint16_t)3 << 5) | (uint16_t)3);
    const uint16_t rim_color = Blend(style_->sclera_edge, style_->iris, 0.22f);
    const uint16_t tear_color = Blend(style_->iris, style_->iris_inner, 0.30f);
    const uint16_t tear_wet = Blend(style_->iris_inner, style_->highlight, 0.60f);
    const float heart_scale = iris_r * 0.38f * (0.9f + 0.25f * heart_pulse_);
    const float hl_x = iris_cx - iris_r * 0.36f;
    const float hl_y = iris_cy - iris_r * 0.40f;
    const float hl2_x = iris_cx + iris_r * 0.34f;
    const float hl2_y = iris_cy + iris_r * 0.30f;

    g.openness = openness;
    g.upper_cover = upper_cover;
    g.lower_raise = lower_raise;
    g.close_amt = close_amt;
    g.gap = gap;
    g.rx = rx;
    g.ry = ry;
    g.inv_rx = inv_rx;
    g.inv_ry = inv_ry;
    g.cos_t = cos_t;
    g.sin_t = sin_t;
    g.ex = ex;
    g.ey = ey;
    g.iris_cx = iris_cx;
    g.iris_cy = iris_cy;
    g.iris_r = iris_r;
    g.pupil_r = pupil_r;
    g.draw_highlight = draw_highlight;
    g.blush_cx = blush_cx;
    g.blush_cy = blush_cy;
    g.tear_x = tear_x;
    g.tear_y = tear_y;
    g.tear_alpha = tear_alpha;
    g.sweat_x = sweat_x;
    g.sweat_y = sweat_y;
    g.sweat_alpha = sweat_alpha;
    g.vein_cx = vein_cx;
    g.vein_cy = vein_cy;
    g.vein_r = vein_r;
    g.skin = skin;
    g.skin_dark = skin_dark;
    g.crease = crease;
    g.pouch_hi = pouch_hi;
    g.blush_final = blush_final;
    g.vein_color = vein_color;
    g.rim_color = rim_color;
    g.tear_color = tear_color;
    g.tear_wet = tear_wet;
    g.heart_scale = heart_scale;
    g.hl_x = hl_x;
    g.hl_y = hl_y;
    g.hl2_x = hl2_x;
    g.hl2_y = hl2_y;
    g.pose = &p;
    g.nose_sign = nose_sign;
    // Gradient LUTs for the sclera shadow bands and iris gradient.
    for (int i = 0; i < 64; ++i) {
        g.sclera_shadow[i] = Blend(style_->sclera, style_->sclera_edge, (float)i / 63.0f * 0.49f);
    }
    for (int i = 0; i < 32; ++i) {
        const float tt = ((float)i + 0.5f) / 32.0f;
        uint16_t c = Blend(style_->iris_inner, style_->iris, tt * 0.85f);
        if (tt > 0.86f) {
            c = Blend(c, style_->iris_ring, (tt - 0.86f) / 0.14f * 0.9f);
        }
        g.iris_grad[i] = c;
    }
    g.inv_shadow_hi = 1.0f / (ry * 0.38f);
    g.inv_shadow_lo = 1.0f / (ry * 0.20f);
    g.inv_iris_span = 1.0f / fmaxf(iris_r - pupil_r, 0.001f);
    return g;
}

uint16_t EyeCompositor::RenderPixel(const EyeGeom& g, float nx, float ny, float r2, float uu,
                                    float vv) const {
    const Pose& p = *g.pose;
    if (r2 > 1.0f) {
        return style_->background;
    }

            // uu/vv (oval-space coords) arrive incrementally from the caller.
            const float rot_y = vv * g.ry;
            const float q_oval = uu * uu + vv * vv;
            const bool in_oval = q_oval < 1.0f;
            const float u = Clampf(uu, -1.3f, 1.3f);
            const float u2 = u * u;
            const float bow = (1.0f - Clampf(u2, 0.0f, 1.0f));

            uint16_t color;
            bool hood = false;
            bool pouch = false;
            if (!in_oval) {
                // Outside the eyeball oval: skin plate with edge darkening
                // only. Skipping the lid-line math here saves the LUT loads
                // and arc computation for ~11% of disc pixels; accessories
                // below still draw over this.
                const float face_t = Clampf(0.78f - ny * 0.18f - r2 * 0.06f, 0.0f, 1.0f);
                const int face_idx = (int)(face_t * 63.0f + 0.5f);
                const float edge = Clampf((r2 - 0.60f) * 0.9f, 0.0f, 0.30f);
                const int edge_idx = (int)(edge * 23.333334f + 0.5f);
                color = skin_lut_edge_[edge_idx][face_idx];
            } else {
            // toward-nose coordinate in oval space: +1 inner edge, -1 outer.
            const float tn = Clampf(g.nose_sign * uu, -1.3f, 1.3f);
            const float cover_tn = tn > 0.0f ? p.lid_inner * tn : p.lid_outer * (-tn);
            // Lid lines follow the oval arc (offset copies of the top/bottom
            // arc), not straight chords. Straight chords across an oval read
            // as a rectangular window; arc-following lines read as a hood
            // pulled over a bulging eyeball - the Larva look. The depth is
            // tapered towards the corners so the visible band closes
            // smoothly into the oval silhouette instead of ending in little
            // horizontal spikes at the sides.
            int lut_idx = (int)((Clampf(uu, -1.0f, 1.0f) + 1.0f) * 127.5f + 0.5f);
            if (lut_idx > 255) lut_idx = 255;
            const float oval_h = g.ry * oval_a_lut_[lut_idx];
            const float arc_taper = taper_lut_[lut_idx];
            const float bow_rad = p.lid_bow * bow * g.ry;
            float upper_line =
                -oval_h + (g.upper_cover + cover_tn) * 2.0f * g.ry * arc_taper - bow_rad * 0.5f;
            float lower_line =
                oval_h - g.lower_raise * 2.0f * g.ry * arc_taper - bow_rad * 0.25f;

            if (g.close_amt > 0.001f) {
                // Blink / squint / wink: walk both lines to the meeting line.
                // The target gap (g.gap, frame-constant) crosses smoothly
                // from -0.06 (fully shut, no discontinuity mid-blink) to a
                // 0.07 slit.
                const float meet = g.ry * 0.12f - bow_rad * 0.6f;
                upper_line = Lerp(upper_line, meet - g.gap * 0.5f, g.close_amt);
                lower_line = Lerp(lower_line, meet + g.gap * 0.5f, g.close_amt);
            } else if (lower_line - upper_line < 0.07f) {
                // Pose-driven squeeze (laughing): keep an arc slit of iris.
                const float mid = 0.5f * (upper_line + lower_line);
                upper_line = mid - 0.035f;
                lower_line = mid + 0.035f;
            }

            hood = rot_y < upper_line;
            pouch = rot_y > lower_line;

            if (hood || pouch) {
                // Skin plate: gradient lighter at the top, darkening
                // towards the disc rim. Hood/pouch sit slightly proud of
                // the plate; g.crease/sheen bands sell the fold. (A pale
                // sclera base layer here was tried in v2.6 and reverted:
                // on the real panels it read worse than the g.skin plate.)
                const float face_t = Clampf(0.78f - ny * 0.18f - r2 * 0.06f, 0.0f, 1.0f);
                const int face_idx = (int)(face_t * 63.0f + 0.5f);
                color = skin_lut_hood_[face_idx];
                if (hood) {
                    const float d_line = upper_line - rot_y;
                    if (d_line < 0.035f) {
                        color = Blend(color, g.crease, 0.7f * (1.0f - d_line / 0.035f));
                    }
                }
                if (pouch) {
                    const float d_line = rot_y - lower_line;
                    if (d_line < 0.06f) {
                        color = Blend(color, g.pouch_hi, 0.55f * (1.0f - d_line / 0.06f));
                    }
                }
            } else {
                // Visible eyeball band between the lids. Hood/pouch shadows
                // both blend towards sclera_edge, so sequential blending
                // equals one blend by a+b-a*b - looked up in the gradient
                // LUT instead of up to two Blend() calls + divisions.
                float sh_a = 0.0f;
                float sh_b = 0.0f;
                {
                    const float d = rot_y - upper_line;
                    if (d < g.ry * 0.38f) sh_a = (1.0f - d * g.inv_shadow_hi) * 0.38f;
                }
                {
                    const float d = lower_line - rot_y;
                    if (d < g.ry * 0.20f) sh_b = (1.0f - d * g.inv_shadow_lo) * 0.18f;
                }
                const float sh = sh_a + sh_b - sh_a * sh_b;
                int sh_idx = (int)(sh * 128.57f + 0.5f);
                if (sh_idx > 63) sh_idx = 63;
                if (sh_idx < 0) sh_idx = 0;
                color = g.sclera_shadow[sh_idx];
                // Oval rim outline (tinted towards the iris so even the
                // black-sclera "dark" g.skin keeps a defined eyeball edge).
                if (q_oval > 0.84f) {
                    const float rim = Clampf((q_oval - 0.84f) / 0.16f, 0.0f, 1.0f);
                    color = Blend(color, g.rim_color, rim * 0.85f);
                }

                // Iris (clipped by the oval band naturally: we are inside it).
                // Distance is compared squared; the sqrt only happens for
                // the few percent of pixels actually on the iris.
                const float idx = nx - g.iris_cx;
                const float idy = ny - g.iris_cy;
                const float d2_iris = idx * idx + idy * idy;
                if (d2_iris < g.iris_r * g.iris_r) {
                    const float d_iris = sqrtf(d2_iris);
                    if (d_iris < g.pupil_r) {
                        color = style_->pupil;
                    } else {
                        const float tt = (d_iris - g.pupil_r) * g.inv_iris_span;
                        int grad_idx = (int)(tt * 32.0f);
                        if (grad_idx > 31) grad_idx = 31;
                        color = g.iris_grad[grad_idx];
                        if (p.spiral > 0.03f) {
                            const float ang = atan2f(idy, idx);
                            const float stripes =
                                0.5f + 0.5f * sinf(ang * 3.0f + d_iris / g.iris_r * 9.0f -
                                                      spiral_phase_ * 6.2831f);
                            const float amt = Clampf(p.spiral, 0.0f, 1.0f) * 0.65f;
                            color = Blend(color, style_->iris_ring, amt * stripes);
                        }
                    }

                    if (g.draw_highlight) {
                        if (p.heart > 0.4f) {
                            // Heart-shaped main highlight: two lobe circles
                            // unioned with a tapering triangle tip below.
                            const float hx = (nx - g.hl_x) / g.heart_scale;
                            const float hy = (ny - g.hl_y) / g.heart_scale;
                            if (hx > -1.4f && hx < 1.4f && hy > -1.2f && hy < 1.4f) {
                                const float lobe_l =
                                    (hx + 0.42f) * (hx + 0.42f) + (hy + 0.30f) * (hy + 0.30f);
                                const float lobe_r =
                                    (hx - 0.42f) * (hx - 0.42f) + (hy + 0.30f) * (hy + 0.30f);
                                const bool in_lobe = lobe_l < 0.23f || lobe_r < 0.23f;
                                // Tip: half-width shrinks linearly to 0 at hy = 1.15.
                                const float tip_half = (1.15f - hy) * 0.62f;
                                const bool in_tip =
                                    hy > -0.15f && hy < 1.15f && fabsf(hx) < tip_half;
                                if (in_lobe || in_tip) {
                                    color = Blend(color, style_->highlight, 0.95f);
                                }
                            }
                        } else {
                            const float hx = nx - g.hl_x;
                            const float hy = ny - g.hl_y;
                            const float hr = g.iris_r * 0.30f;
                            if (hx * hx + hy * hy < hr * hr) {
                                color = style_->highlight;
                            }
                        }
                        const float sx = nx - g.hl2_x;
                        const float sy = ny - g.hl2_y;
                        const float sr = g.iris_r * 0.13f;
                        if (sx * sx + sy * sy < sr * sr) {
                            color = Blend(color, style_->highlight, 0.60f);
                        }
                    }
                    }  // d2_iris < g.iris_r^2
            }
            }  // in_oval

            // Skin-surface accessories (blush/vein/tear/sweat) removed at
            // user request; only in-iris accessories (heart/spiral) remain.
    return color;
}

// The rest of the firmware uses -Os. Optimize the two raster loops for speed
// without fast-math: full-resolution blink frames share CPU1 with the AFE.
// Keep the scope local so this does not grow unrelated application code.
#pragma GCC push_options
#pragma GCC optimize("O3")

void EyeCompositor::RenderEye(uint16_t* out, EyeSide side, bool swap_bytes, int res) {
    if (out == nullptr) {
        return;
    }
    const int w = res > 0 ? res : width_;
    const int h = res > 0 ? res : height_;
    const EyeGeom g = BuildGeom(side);
    const float radius = (float)(w < h ? w : h) * 0.5f - 1.0f;
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;

    const float nx_step = 1.0f / radius;
    // Oval-space coordinates are affine in nx within a row: advance rot_x /
    // rot_y incrementally (one add each per pixel) instead of recomputing
    // the rotation products per pixel.
    const float rot_x_step = g.cos_t * nx_step;
    const float rot_y_step = -g.sin_t * nx_step;
    const float nx0 = (0.5f - cx) / radius;
    for (int y = 0; y < h; ++y) {
        const float ny = ((float)y + 0.5f - cy) / radius;
        const float ny2 = ny * ny;
        const float dy = ny - g.ey;
        float rot_x = g.cos_t * (nx0 - g.ex) + g.sin_t * dy;
        float rot_y = -g.sin_t * (nx0 - g.ex) + g.cos_t * dy;
        uint16_t* row = out + (size_t)y * w;
        float nx = nx0;
        for (int x = 0; x < w; ++x) {
            const uint16_t px =
                RenderPixel(g, nx, ny, nx * nx + ny2, rot_x * g.inv_rx, rot_y * g.inv_ry);
            row[x] = swap_bytes ? (uint16_t)((px >> 8) | (px << 8)) : px;
            nx += nx_step;
            rot_x += rot_x_step;
            rot_y += rot_y_step;
        }
    }
}

void EyeCompositor::RedrawIris(uint16_t* out, EyeSide side, bool swap_bytes, int res) const {
    if (out == nullptr) {
        return;
    }
    const int w = res > 0 ? res : width_;
    const int h = res > 0 ? res : height_;
    const EyeGeom g = BuildGeom(side);
    const EyeGeom other = BuildGeom(side == EyeSide::kLeft ? EyeSide::kRight : EyeSide::kLeft);
    const float radius = (float)(w < h ? w : h) * 0.5f - 1.0f;
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;

    // This eye's iris centre, and where the mirrored other eye's iris sits.
    const float c1x = g.iris_cx, c1y = g.iris_cy;
    const float c2x = -other.iris_cx, c2y = other.iris_cy;
    const float rad = fmaxf(g.iris_r, other.iris_r) * 1.30f;
    const float rad2 = rad * rad;

    const float min_nx = fminf(c1x, c2x) - rad;
    const float max_nx = fmaxf(c1x, c2x) + rad;
    const float min_ny = fminf(c1y, c2y) - rad;
    const float max_ny = fmaxf(c1y, c2y) + rad;
    int x0 = (int)floorf(min_nx * radius + cx);
    int x1 = (int)ceilf(max_nx * radius + cx);
    int y0 = (int)floorf(min_ny * radius + cy);
    int y1 = (int)ceilf(max_ny * radius + cy);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (y1 > h - 1) y1 = h - 1;

    const float nx_step = 1.0f / radius;
    const float rot_x_step = g.cos_t * nx_step;
    const float rot_y_step = -g.sin_t * nx_step;
    for (int y = y0; y <= y1; ++y) {
        const float ny = ((float)y + 0.5f - cy) / radius;
        const float ny2 = ny * ny;
        const float dy = ny - g.ey;
        const float nx_start = ((float)x0 + 0.5f - cx) / radius;
        float rot_x = g.cos_t * (nx_start - g.ex) + g.sin_t * dy;
        float rot_y = -g.sin_t * (nx_start - g.ex) + g.cos_t * dy;
        uint16_t* row = out + (size_t)y * w;
        float nx = nx_start;
        for (int x = x0; x <= x1; ++x) {
            const float d1 = (nx - c1x) * (nx - c1x) + (ny - c1y) * (ny - c1y);
            const float d2 = (nx - c2x) * (nx - c2x) + (ny - c2y) * (ny - c2y);
            if (d1 < rad2 || d2 < rad2) {
                const uint16_t px =
                    RenderPixel(g, nx, ny, nx * nx + ny2, rot_x * g.inv_rx, rot_y * g.inv_ry);
                row[x] = swap_bytes ? (uint16_t)((px >> 8) | (px << 8)) : px;
            }
            nx += nx_step;
            rot_x += rot_x_step;
            rot_y += rot_y_step;
        }
    }
}

#pragma GCC pop_options
