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
// J3 pins in use: 21 (SCLK), 47 (MOSI), 38 (DC), 39 (servo), 40 (right CS).
// J3 pins still free: GPIO1 / GPIO2 (J3-4 / J3-5). Do not use 19/20 (USB),
// 35-37 (octal PSRAM), 43/44 (UART), 45/46 (strapping), 0 (BOOT) or 48 (RGB).
#define EYE_USE_RIGHT_HEADER 1

// Audio : mic on I2S1, speaker on I2S0 (simplex, two independent clocks)
#define AUDIO_INPUT_SAMPLE_RATE 16000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// Two INMP441 microphones share SCK/WS/SD. Their L/R pins are strapped to
// GND and 3V3 respectively so they occupy the I2S left/right slots.
// Set DUAL_MIC_ENABLED to 0 to fall back to the original single microphone.
//
// DUAL_MIC_DISTANCE_MM is the measured centre-to-centre spacing between the
// two INMP441 pickup holes. Measure it on the real housing, do not copy this
// number: every angle below is derived from it, so 5 mm of error is a ~4 %
// scale error on the bearing.
//
// 2026-12-08: 130 -> 100 mm, because 130 mm is too wide for the product
// housing. What changes with the shorter bar (16 kHz, c = 343 m/s):
//   - max delay drops from 6.06 to 4.67 samples (max_lag_ derives itself),
//   - one lag now spans 12.3 deg instead of 9.45 deg at broadside,
//   - the ~5-sample-wide correlation peak (set by the 3 kHz passband, not by
//     the spacing) now fills 57 % of the search window instead of 44 %, so
//     the raw bearing is noisier and endfire (|bearing| > 60 deg) degrades
//     first,
//   - the in-window grating-lobe threshold c/d rises from 2.64 to 3.43 kHz,
//     i.e. the 3.5 kHz low pass is now almost free of rival peaks and must
//     NOT be narrowed.
// The bearing lock needed a rework after this: its deadband was briefly raised
// to 13 deg, but the 2026-12-09 tests showed the per-phrase median is repeatable
// to +-2 deg even on the shorter bar, so the noise is handled in time (one
// evidence per phrase, two phrases to agree) and the deadband went back to
// 8 deg. DOA_BEARING_OFFSET_DEG measured -1.4 deg of error on the centre seat,
// i.e. 2 deg at the servo, so it is fine as is; SERVO_DEG_PER_BEARING is still
// the 130 mm value and needs re-checking with symmetric seats.
#define DUAL_MIC_ENABLED 1
#define DUAL_MIC_DISTANCE_MM 100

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

// Wake-word bearing: while the device idles in wake-word detection the DOA
// keeps correlating (the wake phrase passes the same conf/prom/rms gates as
// speech), but the result is only kept as a *candidate* -- the horn does not
// move on ambient sound. When WakeNet fires ("你好小智"), the freshest
// candidate becomes the locked bearing, so the servo turns to the caller as
// the greeting is prepared instead of waiting for the first post-wake
// utterance (the phrase-corroborated lock needs a confirming phrase). Set to 0 to
// restore the old behaviour (DOA only runs while AFE VAD reports speech;
// the horn stays parked during the wake phrase).
#define DUAL_MIC_WAKE_CANDIDATE_ENABLED 1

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
//
// CHECKED on the 100 mm bar 2026-12-09: the centre seat reads -1.4 to +1.9 deg
// over three phrases, i.e. 2-3 deg at the servo (1.6 gain) - inside the servo's
// own 3 deg step, so -10 stays. Re-measure only if the mic bar is rotated in the
// housing: stand where you want 0, read `med` over 2-3 phrases, subtract it.
#define DOA_BEARING_OFFSET_DEG (-10.0f)
#define DOA_BEARING_SIGN (+1.0f)

// ---- debug log switches (all 0 in the release build) ----------------------
// Each one costs a rebuild to flip, so they are grouped here and documented in
// README "日志与排错". Everything below is OFF for the 2026-12-09 release; the
// normal log is one DOA line per 500 ms plus errors.

// 1 = also log the raw L/R mic RMS every ~3 s while nobody speaks. Use it to
// confirm both microphones carry signal (and stay balanced) before VAD ever
// fires - the first thing to check after re-wiring or replacing a mic.
#define DUAL_MIC_LOG_IDLE_LEVEL 0

// 1 = on any 10 ms block whose samples reach ~88 % of full scale, dump the raw
// I2S words (max one line per second: count per channel, first six L/R pairs).
// Tells "two mics fighting for one slot" (words pinned at 7ffffxxx/80000xxx),
// "slot floating" (random words, VDD or a cold joint) and "slot phase slipped"
// (L == R) apart. Only needed when a mic misbehaves, and it is nearly silent
// otherwise (it only fires on saturation).
#define DUAL_MIC_LOG_RAW_DIAG 0

// Delay applied to the software playback reference handed to the AFE's echo
// canceller, in milliseconds. Keep this at 0 for my-s3-diy: Write() records the
// reference only after i2s_channel_write() has loaded the whole 60 ms chunk
// into the DMA queue, so the first sample of that chunk is about to play when
// StorePlaybackReference() runs. Adding 60 ms here makes the reference STALE:
// while the mic hears the current chunk, the AEC is fed the previous one
// (measured 2026-12-09: `AFE voice out rms` 9000-19000 during TTS with
// `vad=1`, and the ASR transcribing the assistant's own sentences back as
// user input).
//
// Why 0 is exactly right here (2026-12-11, from the DMA geometry rather than
// by trial): one Write() carries a 60 ms Opus frame = 1440 frames at 24 kHz,
// and the DMA ring holds exactly AUDIO_CODEC_DMA_DESC_NUM x AUDIO_CODEC_DMA_FRAME_NUM
// = 6 x 240 = 1440 frames. A blocking i2s_channel_write() therefore cannot
// return until the whole descriptor ring has been drained, so by the time
// StorePlaybackReference() runs, the first sample of that chunk is about to
// leave the DMA. The residual skew is at most ONE descriptor = 10 ms, which is
// what the 2026-12-09 sweep (0 better than 60) actually measured. Do not add
// delay here on "DMA buffering" grounds alone; the number that matters is
// whether one Write() equals the whole DMA capacity, and it does.
// Sweep 0 / 10 / 30 / 60 only if the DMA descriptor geometry changes.
#define DUAL_MIC_REF_DELAY_MS 0

// 1 = one line per second while the speaker is playing, e.g.
//   TX 1440 samples, vol=50, peak=458752000 (of 536854528)
// "peak / of" reads as a percentage of full scale at the current volume. It
// separates the three "text on screen but silent speaker" cases: no line at all
// (nothing reaches the codec), peak=0 (volume 0 or a silent source) and peak
// large (the I2S stream is fine, look at the amp and the speaker wiring).
// OFF now that the 2026-12-09 echo investigation is complete. Turn it back on
// only if "text but no voice" comes back.
#define DUAL_MIC_LOG_TX_LEVEL 0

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
// Header split after the 2026-12-08 rewiring. The SPI data bundle still exits
// toward the right edge of the C board so the wires do not cross the panels,
// but each control line now uses the header its harness actually reaches:
//
//   SCLK / MOSI / DC   -> J3 (right)   GPIO21 / GPIO47 / GPIO38
//   RST (both panels)  -> J1 (left)    GPIO8
//   left eye CS        -> J1 (left)    GPIO17
//   right eye CS       -> J3 (right)   GPIO40
//
// GPIO8 for RST is J1-12, immediately below the left CS on J1-11 (GPIO18), so
// the two left-header eye wires form one adjacent pair in the UPPER half of J1
// and stay far from the 5V on J1-21. GPIO8 is otherwise unused: not strapping
// (0/3/45/46), not USB (19/20), not flash/PSRAM (26-37), not UART0 (43/44).
//
// GPIO40 for the right CS is J3-8, the pin RST used to sit on, i.e. an in-place
// swap on the right header: it is one pin above the servo PWM (GPIO39, J3-9)
// and two above the eye DC (GPIO38, J3-10). GPIO40 is MTDO, but JTAG is already
// unusable here (GPIO39/41/42 carry the servo and the OLED) and flashing and
// logs go over UART on 43/44.
//
// Why not GPIO13/14 (the CS pair before GPIO17/18): they are J1-19/20, i.e. the
// two pins immediately above the 5V on J1-21. One mis-inserted dupont there
// puts 5V straight into a panel input, and that same corner also carried the
// mic's SCK/WS/SD. GPIO17/8 leave only GPIO10/11/12 (mic) near the 5V pin.
//
// NOTE on pin numbers: this block follows the ESP32-S3-DevKitC-1 v1.1 user
// guide, where each header has 22 positions and J1-1 is 3V3. An older version
// of this comment called GPIO13/14 "J1 pins 21/22" and 5V "pin 23"; the guide
// says J1-19/20 are GPIO13/14 and J1-21 is 5V. Count against the silkscreen,
// not that old note: two positions off at the bottom of J1 is the 5V rail.
#define EYE_SPI_RST_PIN GPIO_NUM_8
#define EYE_LEFT_CS_PIN GPIO_NUM_17
#define EYE_SPI_DC_PIN GPIO_NUM_38
#define EYE_SPI_MOSI_PIN GPIO_NUM_47
#define EYE_SPI_SCLK_PIN GPIO_NUM_21
#define EYE_RIGHT_CS_PIN GPIO_NUM_40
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
// servo hanging under the C board. GPIO39 is J3-9, wedged between the right-eye
// CS (GPIO40, J3-8) and the eye DC (GPIO38, J3-10), so the servo wire can
// follow the existing eye bundle down the right edge. GPIO39 is also MTCK, but
// JTAG is already unusable here (GPIO41/42 carry the OLED), and
// flashing/monitoring go over UART on 43/44.
#define SERVO_ENABLED 1
#define SERVO_PWM_PIN GPIO_NUM_39
#define SERVO_CENTER_DEG 90.0f  // servo pulse angle when bearing == 0 (points at user)
// 1.0 so the horn tracks the bearing 1:1: walking from bearing -15 deg to
// +45 deg pans the horn exactly 60 deg. A 100 mm array at 16 kHz makes
// 1 sample == 12.3 deg, so a single window wobbles by more than that for a
// fixed talker; the bearing lock's 8 deg deadband plus the 200 ms evidence
// blocks already remove most of it, so the horn settles instead of jittering.
// Drop to 0.8 only if the horn visibly hunts on the real robot.
// 1.6, not 1.0. The DOA under-reads in this room: a talker standing at endfire
// (90 deg to the mic axis) reached only 3.70 of the 6.06 sample maximum on the
// 130 mm bar, i.e. the reported bearing is roughly 60 % of the truth, and
// every other position undershot by a similar factor. Rather than fight the
// correlator, the mapping is scaled so that the horn lands on the talker.
//
// STILL the 130 mm figure (checked 2026-12-09, not re-measured): the
// compression is a ratio (both the delay and the maximum delay scale with the
// spacing) so 1.6 should still be close, but the lag-0 pull is a larger
// fraction of a shorter span. To verify, sit at two symmetric positions (e.g.
// +-30 deg) and compare `med` against the real angle; raise this if the head
// falls short of you, lower it if it overshoots. Lowering it to 1.0 also makes
// the head calmer: a 30 deg measurement swing then pans 30 deg instead of 48.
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
