#include "servo_panner.h"

#include <esp_log.h>

#include <algorithm>
#include <cmath>

namespace {
constexpr ledc_mode_t kMode = LEDC_LOW_SPEED_MODE;
// Backlight uses LEDC_TIMER_0 / CHANNEL_0, so keep the servo on its own pair.
constexpr ledc_timer_t kTimer = LEDC_TIMER_1;
constexpr ledc_channel_t kChannel = LEDC_CHANNEL_1;
constexpr ledc_timer_bit_t kResolution = LEDC_TIMER_14_BIT;
constexpr uint32_t kFreqHz = 50;
constexpr int kMinPulseUs = 500;
constexpr int kMaxPulseUs = 2500;
constexpr int kPeriodUs = 20000;
constexpr int kDutyMax = (1 << 14) - 1;
// 14-bit resolution at 50 Hz needs a source of at least 819 kHz. XTAL is fixed
// at 40 MHz and always running, so pick it explicitly instead of LEDC_AUTO_CLK:
// AUTO_CLK resolves to the APB clock on many parts, and its divider for 50 Hz
// is coarse enough that the real frame rate drifts off 50 Hz, which SG90 reads
// as a malformed pulse and treats as "no signal" (no movement at all).
constexpr ledc_clk_cfg_t kClockSource = LEDC_USE_XTAL_CLK;
// Ignore sub-degree moves so the pan does not buzz while the bearing is stable.
// 3 deg, not 1.5: the bearing is polled at 10 Hz while a stationary talker
// reads +-5..10 deg of jitter, so a 1.5 deg threshold still let a few of those
// through per second and re-wrote the pulse - exactly the buzz reported after
// the servo settles. The DOA lock's own 10 deg deadband already removes the
// bulk of the jitter before it reaches here, so 3 deg only has to stop the
// last fraction of a step that slipped through.
constexpr float kMinStepDeg = 3.0f;
}  // namespace

ServoPanner::ServoPanner(gpio_num_t pin, float center_deg, float deg_per_bearing, float sign,
                         float min_deg, float max_deg)
    : pin_(pin),
      center_deg_(center_deg),
      deg_per_bearing_(deg_per_bearing),
      sign_(sign),
      min_deg_(min_deg),
      max_deg_(max_deg) {
    ledc_timer_config_t timer = {};
    timer.speed_mode = kMode;
    timer.duty_resolution = kResolution;
    timer.timer_num = kTimer;
    timer.freq_hz = kFreqHz;
    timer.clk_cfg = kClockSource;
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t channel = {};
    channel.gpio_num = pin_;
    channel.speed_mode = kMode;
    channel.channel = kChannel;
    channel.timer_sel = kTimer;
    channel.duty = 0;
    channel.hpoint = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&channel));

    // Park at center so the horn points at the default user position.
    SetAngle(center_deg_);
    ESP_LOGI("Servo", "Pan servo ready on GPIO%d, center=%.0f", (int)pin_, center_deg_);
}

ServoPanner::~ServoPanner() { ledc_stop(kMode, kChannel, 0); }

void ServoPanner::SetBearing(float bearing_deg) {
    const float clamped = std::max(-90.0f, std::min(90.0f, bearing_deg));
    SetAngle(center_deg_ + sign_ * deg_per_bearing_ * clamped);
}

void ServoPanner::SetAngle(float servo_deg) {
    const float deg = std::max(min_deg_, std::min(max_deg_, servo_deg));
    if (primed_ && fabsf(deg - angle_.load()) < kMinStepDeg) {
        return;
    }
    primed_ = true;
    angle_.store(deg);

    const float span = 180.0f;
    const int pulse_us =
        kMinPulseUs + (int)lroundf((deg / span) * (kMaxPulseUs - kMinPulseUs));
    WritePulse(pulse_us);
}

void ServoPanner::SetAngleRaw(float servo_deg) {
    // No [min_deg_, max_deg_] clamp and no deadband: the calibration tools need
    // to step 1 deg at a time and to reach past the configured limits in order
    // to find where the horn actually stops. Only the electrical range is kept
    // as a guard, because 0..180 deg is 500..2500 us and anything outside that
    // is a malformed frame to most analog servos.
    const float deg = std::max(0.0f, std::min(180.0f, servo_deg));
    primed_ = true;
    angle_.store(deg);

    const float span = 180.0f;
    const int pulse =
        kMinPulseUs + (int)lroundf((deg / span) * (kMaxPulseUs - kMinPulseUs));
    WritePulse(pulse);
}

void ServoPanner::WritePulse(int pulse_us) {
    pulse_us_.store(pulse_us);
    const uint32_t duty =
        (uint32_t)((int64_t)pulse_us * kDutyMax / kPeriodUs);
    // ledc_set_duty_and_update() would be the thread-safe option, but it routes
    // through the fade service and fails with ESP_FAIL unless ledc_fade_func_
    // install() was called first, which this driver never does. Plain
    // set_duty + update_duty has no such dependency.
    ledc_set_duty(kMode, kChannel, duty);
    ledc_update_duty(kMode, kChannel);
}
