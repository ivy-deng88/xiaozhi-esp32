#ifndef _MY_S3_DIY_EYE_COMPOSITOR_H_
#define _MY_S3_DIY_EYE_COMPOSITOR_H_

#include <cstddef>
#include <cstdint>

#include "eye_style.h"

// Coarse device-state animation layered under the expression presets.
enum class EyeMode {
    kIdle,
    kListening,
    kThinking,
    kSpeaking,
};

// Visual states. All legacy/server emotion names are mapped onto these by
// ApplyEmotion(). The eyes are drawn Larva-style ("爆笑虫子"): two tall oval
// eyeballs in a coloured hood, a small iris, and emotion carried mostly by
// eyeball squash/stretch, lid hoods, asymmetry and accessories - not by the
// tiny pupil-size changes a photoreal eye relies on.
enum class EyeExpression {
    kDefault,
    kHappy,
    kLaughing,
    kAngry,
    kSad,
    kThinking,
    kSurprised,
    kRelaxed,
    kLoving,
    kConfused,
    kEmbarrassed,
    kPlayful,
};

enum class EyeSide {
    kLeft,
    kRight,
};

// Procedural eye renderer. Pure math on a pixel buffer: no LCD, no LVGL, so
// it can be unit tested / previewed on the host. The two eyes are rendered
// separately (RenderEye) so they can differ: wink, cross-eye, one squinting
// while the other widens - that asymmetry is where most of the comedy lives.
class EyeCompositor {
public:
    // One full pose. Lengths are in units of the screen radius (240px panel
    // => radius ~119). "toward nose" is the inner side of each eye; per-eye
    // fields (squint_l/r, cover_add_l/r) are what make the pair asymmetric.
    struct Pose {
        float eye_rx = 0.72f;        // oval half-width (sclera fills most of the panel)
        float eye_ry = 0.95f;        // oval half-height (tall Larva oval)
        float tilt_deg = 2.0f;       // oval long-axis tilt, top toward nose
        float inset = 0.05f;         // oval centre shift toward the nose
        float eye_y = -0.03f;        // oval centre vertical (down +)
        float gaze_x = 0.0f;
        float gaze_y = 0.10f;        // Larva iris sits slightly below centre
        float converge = 0.0f;       // + cross-eyed, - diverge
        float iris_r = 0.17f;
        float pupil_scale = 1.0f;    // pupil radius = iris_r * 0.44 * scale
        float upper_cover = 0.12f;   // hood over this fraction of oval height
        float lower_raise = 0.10f;   // lower pouch raised this fraction
        float lid_inner = 0.0f;      // extra hood at inner corner (+ angry, - sad)
        float lid_outer = 0.0f;      // extra hood at outer corner
        float lid_bow = 0.08f;       // hood/pouch arc (smile ^^ when large)
        float squint_l = 1.0f;
        float squint_r = 1.0f;
        float cover_add_l = 0.0f;
        float cover_add_r = 0.0f;
        float tear = 0.0f;
        float sweat = 0.0f;
        float blush = 0.0f;
        float heart = 0.0f;          // heart-shaped highlight in the iris
        float spiral = 0.0f;         // spiral iris (confused/dizzy)
        float vein = 0.0f;           // popping anger vein on the hood
    };

    EyeCompositor(int width, int height);

    void SetStyle(const EyeStyle* style);
    const EyeStyle* style() const { return style_; }

    // Gaze target in normalised screen space: x/y each in [-1, 1],
    // positive x is to the right, positive y is downwards.
    void SetGaze(float x, float y);
    // Gaze from a horizontal bearing in degrees (-90 .. +90), 0 = straight ahead.
    void SetGazeAngle(float degrees);
    // Gaze from the 0..1023 coordinates used by legacy emotion tables.
    void SetGazeRaw(int x, int y);

    void SetBlinkEnabled(bool enabled);

    // Audio-active freeze (speaking/TTS playback): blink and wander stop,
    // pose changes cut in 1 frame, so the eye task does essentially no CPU
    // work while audio streams (expression snap frames still render at
    // trigger moments). Released when playback ends.
    void SetFrozen(bool frozen);
    bool frozen() const { return frozen_; }
    void SetIrisScale(float scale);
    void SetMode(EyeMode mode);

    // Unity-scale intensity (0..1): how far the pose travels from the
    // mode base towards the full expression pose.
    bool ApplyEmotion(const char* emotion);
    bool ApplyEmotion(const char* emotion, int duration_ms);
    bool ApplyEmotion(const char* emotion, int duration_ms, float intensity);

    // Advance the animation state machine. Call once per frame.
    void Tick(int64_t now_us);

    EyeMode Mode() const { return mode_; }

    // Render one eye. `out` holds w*h RGB565 pixels (w=h=res, or the full
    // panel size when res=0), optionally byte-swapped on store (GC9A01 wire
    // order) - swapping at store time removes the separate full-frame swap
    // pass over PSRAM (~9ms/frame). Half resolution during conversation
    // modes cuts render work ~4x so frames survive audio preemption.
    void RenderEye(uint16_t* out, EyeSide side, bool swap_bytes = false, int res = 0);

    // Re-render only the iris neighbourhood of an already-rendered frame.
    // Used by the mirrored fast path: the left frame is mirrored into the
    // right buffer (correct for every nose-relative feature: tilt, inset,
    // lid slope, accessory anchors), then the iris disc area is repainted
    // with this eye's own geometry because gaze direction and highlights
    // are screen-space, not nose-relative, and must not be mirrored.
    // Repaints the union of this eye's iris disc and the mirrored other
    // eye's iris disc, so no trace of the mirrored iris remains.
    void RedrawIris(uint16_t* out, EyeSide side, bool swap_bytes = false, int res = 0) const;
    // Backwards-compatible helper: renders the left eye.
    void Render(uint16_t* out);

    bool IsClosed() const { return openness_ < 0.05f; }
    float Openness() const { return openness_; }

    // True while a blink close/hold/open sequence is running (not in the
    // double-blink gap). The display driver steps these frames at a
    // faster cadence than general animation (see DualEyeDisplay).
    bool IsBlinking() const { return blink_start_us_ >= 0 && blink_gap_us_ < 0; }

    // True when both eyes would render identically this frame (same pose,
    // same blink factor, and tear/sweat phases in sync). Lets the display
    // driver take the old fast path - render once, push to both panels -
    // which keeps idle/listening frames at the original ~16 fps instead of
    // paying for two full renders per frame.
    bool EyesSymmetric() const;

    // Hash of everything that can change a rendered pixel (both eye poses,
    // blink factors, accessory phases, style). The display driver compares
    // it frame-to-frame and skips re-rendering/re-pushing when the pose is
    // unchanged - in standby that is essentially always, which removes
    // both the CPU load and the pacing irregularity that read as trembling.
    uint64_t PoseFingerprint(bool include_blink = true) const;

    // Cache only quiet neutral poses; expressions retain the live renderer.
    bool CanCacheBlink() const;
    void RenderBlinkFrame(uint16_t* out, EyeSide side, float openness);
    void DeferBlink(int64_t now_us);

    // One-line diagnostic snapshot for the display driver's frame log.
    void DebugState(char* buf, size_t len) const;

private:
    // Per-eye precomputed geometry/colors for one frame. RenderPixel() is
    // the single source of truth for pixel classification so RenderEye()
    // and RedrawIris() can never drift apart.
    struct EyeGeom {
        const Pose* pose = nullptr;
        float nose_sign = 1.0f;
        float openness = 1.0f;
        float upper_cover = 0.0f;
        float lower_raise = 0.0f;
        float close_amt = 0.0f;
        float gap = 0.07f;  // lid meeting gap, frame-constant (hoisted from per-pixel)
        float rx = 0.0f;
        float ry = 0.0f;
        float inv_rx = 0.0f;
        float inv_ry = 0.0f;
        float cos_t = 1.0f;
        float sin_t = 0.0f;
        float ex = 0.0f;
        float ey = 0.0f;
        float iris_cx = 0.0f;
        float iris_cy = 0.0f;
        float iris_r = 0.0f;
        float pupil_r = 0.0f;
        bool draw_highlight = true;
        float blush_cx = 0.0f;
        float blush_cy = 0.0f;
        float tear_x = 0.0f;
        float tear_y = 0.0f;
        float tear_alpha = 0.0f;
        float sweat_x = 0.0f;
        float sweat_y = 0.0f;
        float sweat_alpha = 0.0f;
        float vein_cx = 0.0f;
        float vein_cy = 0.0f;
        float vein_r = 0.0f;
        float heart_scale = 0.0f;
        float hl_x = 0.0f;
        float hl_y = 0.0f;
        float hl2_x = 0.0f;
        float hl2_y = 0.0f;
        uint16_t skin = 0;
        uint16_t skin_dark = 0;
        uint16_t crease = 0;
        uint16_t pouch_hi = 0;
        uint16_t blush_final = 0;
        uint16_t vein_color = 0;
        uint16_t rim_color = 0;
        uint16_t tear_color = 0;
        uint16_t tear_wet = 0;
        // Per-frame gradient look-up tables (filled in BuildGeom): sclera
        // hood/pouch shadow towards sclera_edge over combined 0..0.49, and
        // the full iris gradient incl. ring. Indexing replaces up to three
        // Blend() calls + two divisions per sclera pixel.
        uint16_t sclera_shadow[64] = {};
        uint16_t iris_grad[32] = {};
        float inv_shadow_hi = 0.0f;  // 1 / (ry * 0.38)
        float inv_shadow_lo = 0.0f;  // 1 / (ry * 0.20)
        float inv_iris_span = 0.0f;  // 1 / max(iris_r - pupil_r, 0.001)
    };

    EyeGeom BuildGeom(EyeSide side) const;
    // Hot path: always_inline keeps the per-pixel function call and the
    // Blend() calls from going through the Xtensa windowed-ABI call
    // overhead (measured ~480 cycles/pixel without it on device).
    // uu/vv are the oval-space coordinates, advanced incrementally by the
    // caller (affine in nx per row) instead of recomputing the rotation
    // per pixel.
    __attribute__((always_inline)) inline uint16_t RenderPixel(const EyeGeom& g, float nx,
                                                               float ny, float r2, float uu,
                                                               float vv) const;

    __attribute__((always_inline)) static inline uint16_t Blend(uint16_t a, uint16_t b, float t);
    void ApplyExpression(EyeExpression expression, int duration_ms, float intensity);
    void ScheduleNextSaccade(int64_t now_us);
    void ScheduleNextBlink(int64_t now_us);

    int width_;
    int height_;
    const EyeStyle* style_;

    EyeMode mode_ = EyeMode::kIdle;
    EyeMode last_mode_for_cut_ = EyeMode::kIdle;
    int64_t mode_start_us_ = 0;

    EyeExpression expression_ = EyeExpression::kDefault;
    int64_t expression_start_us_ = -1;
    int64_t expression_duration_us_ = 0;
    // Envelope progress in clamped accumulated time (not wall time): at
    // 170-300ms wall frame gaps a wall-clock attack/fade completes in 1-2
    // frames and the pose visibly snaps/flips. In anim time the envelope
    // always gets >=3 rendered samples per phase.
    int64_t expr_elapsed_us_ = 0;
    float expression_intensity_ = 1.0f;
    float expression_blend_ = 0.0f;
    bool releasing_ = false;
    Pose from_pose_;
    bool has_from_pose_ = false;

    float manual_gaze_x_ = 0.0f;
    float manual_gaze_y_ = 0.0f;
    bool gaze_override_ = false;
    float manual_iris_scale_ = 1.0f;
    bool iris_override_ = false;

    Pose cur_;                       // smoothed pose (symmetric fields + per-side)
    Pose side_pose_[2];              // final per-eye poses after idle/animation

    // Saccade / wander life layer.
    float wander_x_ = 0.0f;
    float wander_y_ = 0.0f;
    float wander_tx_ = 0.0f;
    float wander_ty_ = 0.0f;
    int64_t next_saccade_us_ = 0;

    bool frozen_ = false;

    // Blink state machine (per eye via mask: 1 = left, 2 = right, 3 = both).
    bool blink_enabled_ = true;
    int64_t next_blink_us_ = 0;
    int64_t blink_start_us_ = -1;
    int64_t blink_duration_us_ = 0;
    uint8_t blink_mask_ = 3;
    bool blink_double_ = false;
    float blink_factor_[2] = {1.0f, 1.0f};
    float openness_ = 1.0f;
    // Blink progress accumulated from clamped frame dt (see Tick): a
    // 300 ms frame gap caused by CPU contention advances the blink by at
    // most 120 ms of phase, so the open->shut->open shape survives
    // irregular sampling instead of snapping.
    int64_t blink_elapsed_us_ = 0;
    int64_t blink_gap_us_ = -1;  // >=0 while waiting to restart a double blink

    // Animation clock: accumulated clamped dt, used for all sin/cos
    // animation phases in place of absolute wall time.
    float anim_t_ = 0.0f;

    // Accessory animation phases.
    float spiral_phase_ = 0.0f;
    // Per-eye accessory phases start in sync: offset phases forced the
    // dual-render path (halved frame rate) during sad/embarrassed and read
    // as left-right trembling on the panels. Intentionally asymmetric
    // expressions (confused, playful wink) still go dual-render via pose.
    float tear_phase_[2] = {0.0f, 0.0f};
    float sweat_phase_[2] = {0.0f, 0.0f};
    float heart_pulse_ = 0.0f;
    float vein_pulse_ = 0.0f;

    int64_t last_tick_us_ = 0;

    // Arc look-up tables over u in [-1, 1] (pose-independent, filled once in
    // the constructor). Member arrays, not stack locals: 2 KB on the stack
    // would trip the IDF frame-size limit in RenderEye.
    float oval_a_lut_[256] = {};
    float taper_lut_[256] = {};

    // Skin gradient look-up tables (style-dependent, refreshed in
    // SetStyle). The skin branch covers most pixels; a table index
    // replaces a Blend() call per pixel.
    uint16_t skin_lut_[64] = {};
    uint16_t skin_lut_hood_[64] = {};
    uint16_t skin_lut_edge_[8][64] = {};
    void RefreshSkinLuts();
};

#endif  // _MY_S3_DIY_EYE_COMPOSITOR_H_
