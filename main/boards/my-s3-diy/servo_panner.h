#ifndef _MY_S3_DIY_SERVO_PANNER_H_
#define _MY_S3_DIY_SERVO_PANNER_H_

#include <driver/gpio.h>
#include <driver/ledc.h>

#include <atomic>

// Open-loop pan servo (SG90-class) driven by the dual-mic bearing.
//
// bearing 0 deg = horn points at the default user position (6 o'clock);
// positive/negative bearing pans toward either side. The mapping is
//   servo_deg = center + sign * deg_per_bearing * clamp(bearing, -90, 90)
// then clamped to [min_deg, max_deg]. Angles are servo pulse angles (0..180),
// not bearings.
class ServoPanner {
public:
    ServoPanner(gpio_num_t pin, float center_deg, float deg_per_bearing, float sign,
                float min_deg, float max_deg);
    ~ServoPanner();

    ServoPanner(const ServoPanner&) = delete;
    ServoPanner& operator=(const ServoPanner&) = delete;

    void SetBearing(float bearing_deg);
    void SetAngle(float servo_deg);
    float angle() const { return angle_.load(); }

    // Calibration only (the MCP tools call this): writes the angle without the
    // [min_deg, max_deg] clamp and without the deadband, so the caller can walk
    // the horn all the way into its mechanical/electrical stops and see exactly
    // which pulse it takes. Still bounded to the electrical range 0..180 deg
    // (500..2500 us), so a typo cannot produce a frame-breaking pulse.
    void SetAngleRaw(float servo_deg);

    // Last pulse written, for the calibration tools' reply text.
    int pulse_us() const { return pulse_us_.load(); }

private:
    void WritePulse(int pulse_us);

    gpio_num_t pin_;
    float center_deg_;
    float deg_per_bearing_;
    float sign_;
    float min_deg_;
    float max_deg_;
    bool primed_ = false;
    std::atomic<float> angle_{0.0f};
    std::atomic<int> pulse_us_{0};
};

#endif  // _MY_S3_DIY_SERVO_PANNER_H_
