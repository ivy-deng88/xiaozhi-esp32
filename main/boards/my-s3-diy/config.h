#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

// ---------------------------------------------------------------------------
// my-s3-diy : ESP32-S3-DevKitC-1 (N16R8) breadboard robot
//   - 0.91" SSD1306 128x32 OLED  -> status text / subtitles
//   - 2x GC9A01 240x240 round    -> eyes (shared SPI bus, separate CS)
//   - INMP441 mic + MAX98357A    -> audio (same pins as bread-compact-wifi)
// See main/boards/my-s3-diy/README.md for the wiring table.
// ---------------------------------------------------------------------------

// Route the eye SPI bundle from the right-hand header so the wires can run
// along the right edge of the 830-hole C board without crossing the panels.
// Safe right-header pins: GPIO1/2, 21, 38-40, 47. Do not use 19/20 (USB),
// 35-37 (octal PSRAM), 43/44 (UART), 45/46 (strapping), 0 (BOOT) or 48 (RGB).
#define EYE_USE_RIGHT_HEADER 1

// Audio : mic on I2S1, speaker on I2S0 (simplex, two independent clocks)
#define AUDIO_INPUT_SAMPLE_RATE 16000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// Two INMP441 microphones share SCK/WS/SD. Their L/R pins are strapped to
// GND and 3V3 respectively so they occupy the I2S left/right slots.
// Set DUAL_MIC_ENABLED to 0 to fall back to the original single microphone.
// DUAL_MIC_DISTANCE_MM is the measured centre-to-centre spacing between the
// two INMP441 pickup holes (currently about 130 mm on the C-board layout).
#define DUAL_MIC_ENABLED 1
#define DUAL_MIC_DISTANCE_MM 130

// Gain applied only to the left channel of the DOA copy (the mono ASR path is
// never scaled). The two INMP441 boards are not equally sensitive.
//
// History: 3.0 was measured when the original left mic was weak. After that
// mic was replaced the pair reads L/R ~= 1.4 at unity, but 3.0 stayed in, so
// every window landed at ratio 3.0-4.3 and blew straight past kMaxRmsRatio
// (2.5) - DOA reported "suppressed reason=ratio" on every single utterance
// even when conf reached 0.91. 0.7 = 1/1.45 balances the pair again.
//
// Verify with the "mic idle ac L=.. R=.." line: that log prints the DOA copy,
// i.e. already multiplied by this gain, so raw L = logged L / gain. Raw L/R
// should sit near 1.0 (anywhere under 2.0 keeps the ratio gate happy).
#define DUAL_MIC_LEFT_GAIN 0.7f

// Which stereo slot feeds the mono ASR / wake-word path:
//   0 = left mic, 1 = right mic, 2 = average of both.
// The left channel used to show intermittent full-scale noise, which turned
// out to be the eye panels' 3.3V/GND feed injecting into the shared ground;
// the mono path was routed to the right mic while that was being fixed. Set
// back to 2 (average) once both microphones are verified clean.
#define DUAL_MIC_MONO_CHANNEL 1

// Full-duplex echo reference. The hardware is simplex (mic on I2S1, speaker on
// I2S0), so the AFE echo canceller gets a software reference: Write() keeps
// what it just played to the speaker, resamples it to the input rate, and
// Read() returns interleaved [mic, reference] frames. That is what lets the
// device keep listening while the assistant talks, i.e. barge-in.
//
// Must stay a compile-time decision: input_channels_ feeds the AFE input format
// ("MR"), which is fixed when the engine is created, and it also sizes the
// AudioService input resampler.
//
// 2026-12-03 it had to be parked at 0: the left mic channel was intermittently
// railing to full scale (idle log ac L=109 -> 99940 -> 125 -> 99829), which
// killed the DOA level-ratio gate. That mic has since been replaced and the pair
// now reads L/R ~= 1.1-1.3 at unity, so the reference is back on.
#define DUAL_MIC_PLAYBACK_REFERENCE 1

// Bearing frame used by the logs, the DOA target lock and the pan servo.
//
// The two mics sit left/right, so the 0 deg axis is the line through the
// robot's 12 AND 6 o'clock: a two-mic array cannot tell "in front" from
// "behind" (both give the same number). The user sits at 6 o'clock, so the
// bearing is already ~0 there - no 180 deg rotation is needed or even
// meaningful, it would only fold every real angle into the back half.
//
// DOA_BEARING_SIGN mirrors left/right. Default +1 keeps the measured
// convention (positive = source on the right-hand mic side), so old and new
// logs stay comparable; set -1.0f if you would rather have the numbers match
// the robot's own frame once it is declared to be facing you.
//
// DOA_BEARING_OFFSET_DEG rotates the zero so that the seat you call "straight
// in front of me" reads 0. It calibrates the mic bar being mounted at an angle
// relative to that seat.
//
// 2026-11-30: three seats measured at left 0 deg, centre +31, right +70 in the
// raw frame, so the zero sat half way: -((0 + 70) / 2) = -35.
//
// 2026-12-06 recalibration, after the left mic was replaced and
// DUAL_MIC_LEFT_GAIN went 3.0 -> 0.7: only the centre seat was measured, 18
// accepted samples over three phrases, median -25.5 / mean -24.8 (spread
// -15..-29, which is the +-7 deg a 160 ms window gives at 9.45 deg per lag).
// Offset therefore becomes -35 - (-25) = -10; left/right then read about
// -35 / +28.
//
// Recipe: stand where you want 0, read the median raw over 2-3 phrases, then
// set this to old_offset - raw. Better still, rotate the C board so the bar is
// square to your seat and put this back to 0 - then the numbers are true
// bearings.
#define DOA_BEARING_OFFSET_DEG (-10.0f)
#define DOA_BEARING_SIGN (+1.0f)

// Debug: log the raw L/R mic RMS every ~3 s even when nobody is speaking, so
// you can confirm the microphones carry signal before VAD/wake ever fires.
// Set to 1 again if a mic dies or is re-wired; 0 keeps the idle log quiet.
#define DUAL_MIC_LOG_IDLE_LEVEL 1

// Debug: on any 10 ms block whose samples reach ~88 % of full scale, dump the
// raw I2S words (max one line per second, count per channel, first six L/R
// pairs). Tells "two mics fighting for one slot" (words pinned at
// 7ffffxxx/80000xxx), "slot floating" (random words, VDD or a cold joint) and
// "slot phase slipped" (L == R) apart. Turn back to 0 after the fix.
#define DUAL_MIC_LOG_RAW_DIAG 1

// I2S mic pins moved to the lower left header, next to the C board.
#define AUDIO_I2S_MIC_GPIO_WS GPIO_NUM_10
#define AUDIO_I2S_MIC_GPIO_SCK GPIO_NUM_11
#define AUDIO_I2S_MIC_GPIO_DIN GPIO_NUM_12
#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_7
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_15
#define AUDIO_I2S_SPK_GPIO_LRCK GPIO_NUM_16

// Buttons
#define BOOT_BUTTON_GPIO GPIO_NUM_0
#if EYE_USE_RIGHT_HEADER
// GPIO 40 / 47 are used by the eye SPI bundle. The optional buttons are not
// wired yet, so only the BOOT button stays active.
#define CHAT_BUTTON_GPIO GPIO_NUM_NC
#define VOLUME_UP_BUTTON_GPIO GPIO_NUM_NC
#define VOLUME_DOWN_BUTTON_GPIO GPIO_NUM_NC
#else
#define CHAT_BUTTON_GPIO GPIO_NUM_47
#define VOLUME_UP_BUTTON_GPIO GPIO_NUM_40
#define VOLUME_DOWN_BUTTON_GPIO GPIO_NUM_39
#endif

// Status LED: onboard WS2812 of the DevKitC-1
#define BUILTIN_LED_GPIO GPIO_NUM_48

// OLED (I2C) : status / subtitle surface.
// The current breadboard uses GPIO42 for SDA and GPIO41 for SCL.
#define DISPLAY_SDA_PIN GPIO_NUM_42
#define DISPLAY_SCL_PIN GPIO_NUM_41
#define DISPLAY_WIDTH 128

#if defined(CONFIG_OLED_SSD1306_128X64)
#define DISPLAY_HEIGHT 64
#elif defined(CONFIG_OLED_SSD1306_128X32)
#define DISPLAY_HEIGHT 32
#else
#error "OLED display type is not selected (CONFIG_OLED_SSD1306_128X32/128X64)"
#endif

#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y true

// OLED content mode:
//   0 = status / system messages / notifications only (recommended)
//   1 = also stream conversation subtitles (useful when debugging, costs CPU)
#define OLED_SHOW_SUBTITLES 0

// Dual GC9A01 eyes (shared SPI2, separate chip selects)
#define EYE_LCD_WIDTH 240
#define EYE_LCD_HEIGHT 240

#if EYE_USE_RIGHT_HEADER
// Right-hand header. The signal bundle exits toward the right edge of the C
// board, keeping the two round panels clear. Only the two CS wires use the
// left-hand header, in its UPPER half: left CS = GPIO17, right CS = GPIO18.
//
// Why not GPIO13/14 (the previous choice): those are J1 pins 21/22, i.e. the
// two pins immediately above the J1 5V pin (pin 23). One mis-inserted dupont
// there puts the board's 5V rail straight into a panel's CS input, and that
// same corner also carried the mic's SCK/WS/SD wires. Moving the CS pair up to
// GPIO17/18 leaves only GPIO10/11/12 (mic) near the 5V pin.
// GPIO17/18 are otherwise free: not strapping (0/3/45/46), not USB (19/20),
// not flash/PSRAM (26-37), not UART0 (43/44), not the RGB LED (48).
#define EYE_SPI_RST_PIN GPIO_NUM_40
#define EYE_LEFT_CS_PIN GPIO_NUM_17
#define EYE_SPI_DC_PIN GPIO_NUM_38
#define EYE_SPI_MOSI_PIN GPIO_NUM_47
#define EYE_SPI_SCLK_PIN GPIO_NUM_21
#define EYE_RIGHT_CS_PIN GPIO_NUM_18
#else
#define EYE_SPI_SCLK_PIN GPIO_NUM_12
#define EYE_SPI_MOSI_PIN GPIO_NUM_11
#define EYE_SPI_DC_PIN GPIO_NUM_13
#define EYE_SPI_RST_PIN GPIO_NUM_10
#define EYE_LEFT_CS_PIN GPIO_NUM_14
#define EYE_RIGHT_CS_PIN GPIO_NUM_21
#endif

// Both GC9A01 panels are mounted on the 830-hole C board. The right panel uses
// its own CS while all other SPI pins are shared with the left panel.
#define EYE_RIGHT_ENABLED 1

// The 7-pin GC9A01 module has no BLK pin: its backlight is tied to VCC inside
// the module and stays on. Blinking is drawn as eyelids by the eye renderer.
#define EYE_SPI_CLOCK_HZ (40 * 1000 * 1000)

// Eye skin used on first boot; switchable at runtime with the MCP tool
// "self.eye.set_style" (the choice is stored in NVS).
#define EYE_DEFAULT_STYLE "default"

// Pan servo (step 4). The two mics are mounted left/right, so a DOA bearing
// of 0 deg is the line through the array's axis: its front (12 o'clock) AND
// back (6 o'clock) both map to 0. The user faces the robot, so bearing 0
// already points at the user; positive/negative pans toward either side.
//
// The servo is parked so its horn points at the user at bearing 0 and follows
// the bearing while the user speaks. The user stands directly opposite the
// robot and only walks across its front, so the whole walk stays inside
// roughly +-60 deg of bearing, far from the +-90 deg endfire limit.
//
// SERVO_PWM_PIN is on the right-hand header (J3) because that side faces the
// servo hanging under the C board. Of the pins left free there (GPIO1, GPIO2,
// GPIO39), GPIO39 sits directly below GPIO40, which the eye RST already uses,
// so the servo wire can follow the existing eye bundle down the right edge.
// GPIO39 is also MTCK, but JTAG is already unusable here (GPIO41/42 carry the
// OLED), and flashing/monitoring go over UART on 43/44.
#define SERVO_ENABLED 1
#define SERVO_PWM_PIN GPIO_NUM_39
#define SERVO_CENTER_DEG 90.0f  // servo pulse angle when bearing == 0 (points at user)
// 1.0 so the horn tracks the bearing 1:1: walking from bearing -15 deg to
// +45 deg pans the horn exactly 60 deg. A 130 mm array at 16 kHz still makes
// 1 sample == 9.45 deg, so the bearing wobbles by +-5..10 deg for a fixed
// talker; the bearing lock's 5 deg deadband and 20 deg/s slew limit already
// remove most of that, so the horn drifts over smoothly instead of jittering.
// Drop to 0.8 only if the horn visibly hunts on the real robot.
// 1.6, not 1.0. The DOA under-reads in this room: a talker standing at endfire
// (90 deg to the mic axis) reached only 3.70 of the 6.06 sample maximum, i.e.
// the reported bearing is roughly 60% of the truth, and every other position
// undershot by a similar factor. Rather than fight the correlator, the mapping
// is scaled so that the horn lands on the talker; re-check at three positions
// and trim this if the head still falls short (higher) or overshoots (lower).
#define SERVO_DEG_PER_BEARING 1.6f
#define SERVO_SIGN (+1.0f)  // flip to -1.0f if the horn pans the wrong way
// Start narrow and widen only after calibration (see README, MCP tools).
// 30/150 deg maps to 833/2167 us, inside the 900..2100 us that some MG996
// samples accept. The previous 20/160 maps to 722/2278 us: on such a unit the
// horn sits against the internal stop, stalls at ~2 A, buzzes and heats up.
// Walk the horn to its real stops with self.servo.set_angle / sweep first.
#define SERVO_MIN_DEG 30.0f
#define SERVO_MAX_DEG 150.0f

// Seating the horn needs no special mode: on every power-up the code writes
// SERVO_CENTER_DEG once and the follower only moves when the DOA produces a
// locked bearing, i.e. when somebody speaks. So "power-cycle, stay quiet, seat
// the horn on the spline" is enough - and it stays put for as long as you stay
// quiet. (MG996 is a 25T spline, so one tooth is 14.4 deg.)
//
// If the horn instead keeps turning slowly forever, the servo is a
// continuous-rotation unit, not a 180 deg one: 1500 us means "stop" there.

#if SERVO_ENABLED && !EYE_USE_RIGHT_HEADER
#error "SERVO_PWM_PIN (GPIO39) collides with VOLUME_DOWN_BUTTON_GPIO in the left-header layout"
#endif

#endif  // _BOARD_CONFIG_H_
