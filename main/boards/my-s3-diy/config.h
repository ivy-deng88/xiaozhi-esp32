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
// two INMP441 pickup holes (currently about 55 mm on this breadboard).
#define DUAL_MIC_ENABLED 1
#define DUAL_MIC_DISTANCE_MM 55

// The A-board (left channel) INMP441 is currently much quieter than the
// B-board mic. This gain is applied only to the left channel before AFE/DOA.
#define DUAL_MIC_LEFT_GAIN 3.0f

#define AUDIO_I2S_MIC_GPIO_WS GPIO_NUM_4
#define AUDIO_I2S_MIC_GPIO_SCK GPIO_NUM_5
#define AUDIO_I2S_MIC_GPIO_DIN GPIO_NUM_6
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
// Keep the bread-compact-wifi pins so the already-working breadboard wiring
// does not have to be moved when switching from the official firmware.
#define DISPLAY_SDA_PIN GPIO_NUM_41
#define DISPLAY_SCL_PIN GPIO_NUM_42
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
// left-hand header: left CS = GPIO13, right CS = GPIO14.
#define EYE_SPI_RST_PIN GPIO_NUM_40
#define EYE_LEFT_CS_PIN GPIO_NUM_13
#define EYE_SPI_DC_PIN GPIO_NUM_38
#define EYE_SPI_MOSI_PIN GPIO_NUM_47
#define EYE_SPI_SCLK_PIN GPIO_NUM_21
#define EYE_RIGHT_CS_PIN GPIO_NUM_14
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

// Servo (step 4, not driven yet)
#define SERVO_PWM_PIN GPIO_NUM_18

#endif  // _BOARD_CONFIG_H_
