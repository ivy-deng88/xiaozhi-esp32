#include "wifi_board.h"

#include "application.h"
#include "assets/lang_config.h"
#include "button.h"
#include "codecs/no_audio_codec.h"
#include "composite_display.h"
#include "config.h"
#include "dual_eye_display.h"
#include "dual_mic_audio_codec.h"
#include "led/single_led.h"
#include "mcp_server.h"
#include "servo_panner.h"
#include "settings.h"

#include <display/oled_display.h>

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/ledc.h>
#include <driver/spi_common.h>
#include <esp_lcd_gc9a01.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cmath>
#include <cstdio>

#include <memory>

#define TAG "MyS3Diy"

class MyS3DiyBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t oled_i2c_bus_ = nullptr;
    Button boot_button_;
    Button chat_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    CompositeDisplay* display_ = nullptr;
    // Set by GetAudioCodec() when the dual-mic path is compiled in. The pan
    // servo task reads the bearing from here instead of casting the codec it
    // gets back from Board::GetAudioCodec(): the build runs with -fno-rtti, so
    // dynamic_cast is unavailable and a static_cast would silently reinterpret
    // a single-mic codec if DUAL_MIC_ENABLED were flipped off.
    DualMicAudioCodec* dual_mic_codec_ = nullptr;
    std::unique_ptr<ServoPanner> servo_;

    // Calibration override. While servo_manual_ is set the pan task stops
    // following the DOA and just holds servo_manual_deg_; self.servo.release
    // hands control back. A sweep advances that angle by servo_step_ on each
    // 100 ms task tick, so a sweep never blocks the MCP task.
    std::atomic<bool> servo_manual_{false};
    std::atomic<float> servo_manual_deg_{SERVO_CENTER_DEG};
    std::atomic<bool> servo_sweep_{false};
    std::atomic<float> servo_sweep_to_{0.0f};
    std::atomic<float> servo_step_{0.0f};

    // ---------------------------------------------------------------- OLED

    void InitializeOledI2c() {
        i2c_master_bus_config_t bus_config = {};
        bus_config.i2c_port = I2C_NUM_0;
        bus_config.sda_io_num = DISPLAY_SDA_PIN;
        bus_config.scl_io_num = DISPLAY_SCL_PIN;
        bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_config.glitch_ignore_cnt = 7;
        bus_config.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &oled_i2c_bus_));
    }

    std::unique_ptr<OledDisplay> CreateOledDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        esp_lcd_panel_io_i2c_config_t io_config = {};
        io_config.dev_addr = 0x3C;
        io_config.scl_speed_hz = 400 * 1000;
        // 0 (the default) means "wait forever" for this driver: a stuck bus
        // would hang LVGL flush/board init with no error log at all. A finite
        // timeout turns a wiring/bus fault into a visible I2C error instead.
        io_config.transaction_timeout_ms = 1000;
        io_config.control_phase_bytes = 1;
        io_config.dc_bit_offset = 6;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        io_config.flags.dc_low_on_data = 0;
        io_config.flags.disable_control_phase = 0;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(oled_i2c_bus_, &io_config, &panel_io));

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = (uint8_t)DISPLAY_HEIGHT,
        };
        panel_config.vendor_config = &ssd1306_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io, &panel_config, &panel));

        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
        if (esp_lcd_panel_init(panel) != ESP_OK) {
            ESP_LOGE(TAG, "OLED init failed");
            return nullptr;
        }
        esp_lcd_panel_invert_color(panel, false);
        esp_lcd_panel_disp_on_off(panel, true);

        return std::make_unique<OledDisplay>(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                             DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    // ------------------------------------------------------------ dual eyes

    void InitializeEyeSpiBus() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = EYE_SPI_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = EYE_SPI_SCLK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        // A whole frame is pushed in one call, so allow the full transfer size.
        buscfg.max_transfer_sz = EYE_LCD_WIDTH * EYE_LCD_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
        ESP_LOGI(TAG, "Eye SPI bus initialized");
    }

    esp_lcd_panel_handle_t CreateEyePanel(gpio_num_t cs, esp_lcd_panel_io_handle_t& panel_io) {
        esp_lcd_panel_handle_t panel = nullptr;

        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = cs;
        io_config.dc_gpio_num = EYE_SPI_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = EYE_SPI_CLOCK_HZ;
        // One transaction descriptor per panel. Buffer lifetime is enforced
        // separately by DualEyeDisplay's on_color_trans_done callback.
        io_config.trans_queue_depth = 1;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        // The eye framebuffers live in PSRAM. Without this flag the SPI driver
        // allocates a ~115 KB internal-DMA bounce buffer for every frame, which
        // fails once Wi-Fi/AFE have claimed the internal RAM. Let the DMA read
        // the PSRAM buffer directly instead.
        io_config.flags.psram_dma_direct = 1;
        ESP_ERROR_CHECK(
            esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_config, &panel_io));

        esp_lcd_panel_dev_config_t panel_config = {};
        // RST is shared between the two panels and driven manually below, so the
        // driver must not touch it (a second esp_lcd_panel_reset would knock the
        // already initialised panel back into an unusable state).
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(panel_io, &panel_config, &panel));
        return panel;
    }

    std::unique_ptr<DualEyeDisplay> CreateEyeDisplay() {
        esp_lcd_panel_io_handle_t left_io = nullptr;
        esp_lcd_panel_io_handle_t right_io = nullptr;
        esp_lcd_panel_handle_t left = CreateEyePanel(EYE_LEFT_CS_PIN, left_io);
#if EYE_RIGHT_ENABLED
        esp_lcd_panel_handle_t right = CreateEyePanel(EYE_RIGHT_CS_PIN, right_io);
#else
        esp_lcd_panel_handle_t right = nullptr;
        ESP_LOGI(TAG, "Single-eye bring-up: right panel disabled");
#endif
        ESP_LOGI(TAG,
                 "Eye mode: %s (left CS=%d, right CS=%d, SCLK=%d, MOSI=%d, DC=%d, RST=%d)",
                 right != nullptr ? "dual" : "single", (int)EYE_LEFT_CS_PIN,
                 right != nullptr ? (int)EYE_RIGHT_CS_PIN : -1, (int)EYE_SPI_SCLK_PIN,
                 (int)EYE_SPI_MOSI_PIN, (int)EYE_SPI_DC_PIN, (int)EYE_SPI_RST_PIN);

        // Both panels share the reset line: pulse it once, then initialise both.
        gpio_config_t rst_cfg = {};
        rst_cfg.pin_bit_mask = 1ULL << EYE_SPI_RST_PIN;
        rst_cfg.mode = GPIO_MODE_OUTPUT;
        gpio_config(&rst_cfg);
        gpio_set_level(EYE_SPI_RST_PIN, 0);
        vTaskDelay(pdMS_TO_TICKS(20));
        gpio_set_level(EYE_SPI_RST_PIN, 1);
        vTaskDelay(pdMS_TO_TICKS(120));

        for (auto panel : {left, right}) {
            if (panel == nullptr) {
                continue;
            }
            ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
            esp_lcd_panel_invert_color(panel, true);
            esp_lcd_panel_swap_xy(panel, false);
            esp_lcd_panel_mirror(panel, false, false);
            ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
        }

        return std::make_unique<DualEyeDisplay>(left, right, EYE_LCD_WIDTH, EYE_LCD_HEIGHT,
                                                left_io, right_io);
    }

    // ------------------------------------------------------------ eye skins

    void InitializeEyeStyle() {
        Settings settings("eye");
        std::string style = settings.GetString("style", EYE_DEFAULT_STYLE);
        if (!display_->eyes()->SetStyle(style.c_str())) {
            ESP_LOGW(TAG, "Unknown eye style '%s', falling back to %s", style.c_str(),
                     EYE_DEFAULT_STYLE);
            display_->eyes()->SetStyle(EYE_DEFAULT_STYLE);
        }
    }

    void RegisterEyeTools() {
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddTool(
            "self.eye.set_style",
            "切换双眼皮肤，立即生效并保存。内置皮肤：default（蓝瞳）、dark（红瞳）、cute（粉瞳）",
            PropertyList({Property("style", kPropertyTypeString, std::string(EYE_DEFAULT_STYLE))}),
            [this](const PropertyList& properties) -> ReturnValue {
                auto style = properties["style"].value<std::string>();
                if (!display_->eyes()->SetStyle(style.c_str())) {
                    return std::string("unknown style: " + style);
                }
                Settings settings("eye", true);
                settings.SetString("style", style);
                return true;
            });

        mcp_server.AddTool(
            "self.eye.set_emotion",
            "临时切换双眼表情，持续数秒后自动恢复。12 种视觉状态：neutral(默认)/喜/乐/怒/哀/"
            "思考/惊/困放松/爱(loving)/困惑/害羞/调皮(wink)；happy/angry/sad/laughing/loving/"
            "confused/embarrassed/winking 等表情名都可直接使用。",
            PropertyList({
                Property("emotion", kPropertyTypeString, std::string("neutral")),
                Property("duration_ms", kPropertyTypeInteger, 3000, 200, 10000),
                Property("intensity", kPropertyTypeInteger, 80, 0, 100),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto emotion = properties["emotion"].value<std::string>();
                int duration_ms = properties["duration_ms"].value<int>();
                int intensity = properties["intensity"].value<int>();
                Application::GetInstance().Schedule([this, emotion, duration_ms, intensity]() {
                    display_->eyes()->SetEmotion(emotion.c_str(), duration_ms, intensity / 100.0f);
                });
                return true;
            });
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        chat_button_.OnPressDown([this]() { Application::GetInstance().StartListening(); });
        chat_button_.OnPressUp([this]() { Application::GetInstance().StopListening(); });

        volume_up_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });
        volume_up_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });
        volume_down_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }

    // ---------------------------------------------------------------- servo

#if SERVO_ENABLED
    static void ServoTaskEntry(void* arg) { static_cast<MyS3DiyBoard*>(arg)->ServoTask(); }

    void ServoTask() {
        // Let Wi-Fi / AFE / audio bring-up finish before forcing the codec.
        vTaskDelay(pdMS_TO_TICKS(3000));
        float last_bearing = NAN;  // force one write on the first tick
        float last_manual = NAN;   // same, for the calibration path
        for (;;) {
            if (servo_ != nullptr && servo_manual_.load()) {
                // Calibration mode: hold / advance the manual angle and leave
                // the DOA path alone until self.servo.release.
                float target = servo_manual_deg_.load();
                if (servo_sweep_.load()) {
                    const float step = servo_step_.load();
                    const float to = servo_sweep_to_.load();
                    // Land exactly on the endpoint instead of overshooting it.
                    if ((step > 0.0f && target + step >= to) ||
                        (step < 0.0f && target + step <= to)) {
                        target = to;
                        servo_sweep_.store(false);
                    } else {
                        target += step;
                    }
                    servo_manual_deg_.store(target);
                }
                // Same rule as the DOA path: rewrite only on change. Repeating
                // the identical pulse 10x/s makes an analog servo hunt inside
                // its deadband, and that buzz is exactly the signal this
                // calibration is listening for.
                if (isnan(last_manual) || fabsf(target - last_manual) > 0.0f) {
                    servo_->SetAngleRaw(target);
                    last_manual = target;
#if DUAL_MIC_ENABLED
                    // The motor sweeping next to the mics must not feed the
                    // correlator (it would otherwise chase its own noise).
                    if (dual_mic_codec_ != nullptr) {
                        dual_mic_codec_->SuppressDoaAfterServoMove();
                    }
#endif
                }
                // Force one bearing write once control returns, so the horn does
                // not wait for the bearing to change before moving back.
                last_bearing = NAN;
            } else {
#if DUAL_MIC_ENABLED
                if (dual_mic_codec_ != nullptr && servo_ != nullptr) {
                    // The echo canceller does not remove the playback
                    // completely, and whatever survives it in the mic pair
                    // still satisfies VAD and the DOA gates. Steering on that
                    // means the head turns towards its own speaker, which reads
                    // as the robot looking at itself while it talks. Hold the
                    // last target for the whole playback instead: a
                    // conversation only moves the head when the user is
                    // actually the one talking.
                    //
                    // The gate is the codec's playback latch, NOT the device
                    // state. The state was the original gate, but it is not a
                    // reliable proxy for "the speaker is quiet": after an abort
                    // the client can sit in Speaking waiting for a `tts stop`
                    // that never arrives, and the 2026-12-09 log shows exactly
                    // that - four seconds of Speaking with no audio playing,
                    // during which the head was frozen even though the DOA had
                    // fresh bearings. The latch is set by Write() and decays
                    // 400 ms after the last frame, so it tracks the speaker
                    // itself.
                    if (!dual_mic_codec_->IsPlaybackSuppressing()) {
                        // Only write when the target actually moved. Rewriting
                        // the same pulse 10 times a second keeps an analog servo
                        // comparing its position against the command
                        // continuously, which is what hums and buzzes once the
                        // horn already sits at the target angle.
                        const float bearing = dual_mic_codec_->GetLockedAngle();
                        if (isnan(last_bearing) || fabsf(bearing - last_bearing) > 0.0f) {
                            servo_->SetBearing(bearing);
                            last_bearing = bearing;
                            // Keep the correlator deaf while the horn sweeps
                            // to the new target, so motor noise cannot form
                            // the next evidence blocks.
                            dual_mic_codec_->SuppressDoaAfterServoMove();
                        }
                    }
                }
#endif
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    void RegisterServoTools() {
        auto& mcp_server = McpServer::GetInstance();

        mcp_server.AddTool(
            "self.servo.set_angle",
            "标定用：把转头舵机转到指定角度（0~180），绕过硬限位和死区。调用后自动跟随暂停，"
            "直到 self.servo.release。★ 从小角度开始，听到嗡嗡声或齿轮顶住就立刻往回收。",
            PropertyList({Property("deg", kPropertyTypeInteger, 0, 180)}),
            [this](const PropertyList& properties) -> ReturnValue {
                if (servo_ == nullptr) {
                    return std::string("servo disabled");
                }
                const float deg = (float)properties["deg"].value<int>();
                servo_sweep_.store(false);
                servo_manual_deg_.store(deg);
                servo_manual_.store(true);
                // Write now so the reply does not lag by one task tick.
                servo_->SetAngleRaw(deg);
                char buf[80];
                snprintf(buf, sizeof(buf), "deg=%.1f pulse=%dus (manual, DOA paused)",
                         servo_->angle(), servo_->pulse_us());
                return std::string(buf);
            });

        mcp_server.AddTool(
            "self.servo.sweep",
            "标定用：从 from 到 to 每 100ms 走 step 度，用来找机械限位。扫完停在 to，"
            "不会自动交还，需要 self.servo.release。",
            PropertyList({
                Property("from", kPropertyTypeInteger, 0, 180),
                Property("to", kPropertyTypeInteger, 0, 180),
                Property("step", kPropertyTypeInteger, 1, 10),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                if (servo_ == nullptr) {
                    return std::string("servo disabled");
                }
                const float from = (float)properties["from"].value<int>();
                const float to = (float)properties["to"].value<int>();
                const int step = properties["step"].value<int>();
                const float dir = (to >= from) ? (float)step : -(float)step;
                servo_manual_deg_.store(from);
                servo_sweep_to_.store(to);
                servo_step_.store(dir);
                servo_manual_.store(true);
                servo_sweep_.store(true);
                servo_->SetAngleRaw(from);
                char buf[80];
                snprintf(buf, sizeof(buf), "sweep %.0f -> %.0f, %.0f deg / 100ms", from, to,
                         dir);
                return std::string(buf);
            });

        mcp_server.AddTool("self.servo.release",
                           "结束标定，把转头舵机交还给声源定位（DOA）。", PropertyList(),
                           [this](const PropertyList&) -> ReturnValue {
                               servo_sweep_.store(false);
                               servo_manual_.store(false);
                               return std::string("servo released to DOA");
                           });
    }

    void InitializeServo() {
        servo_ = std::make_unique<ServoPanner>(SERVO_PWM_PIN, SERVO_CENTER_DEG,
                                               SERVO_DEG_PER_BEARING, SERVO_SIGN,
                                               SERVO_MIN_DEG, SERVO_MAX_DEG);
        if (xTaskCreatePinnedToCore(ServoTaskEntry, "servo_pan", 3072, this, 1, nullptr, 0) !=
            pdPASS) {
            ESP_LOGE(TAG, "Failed to start servo task");
        } else {
            ESP_LOGI(TAG, "Servo pan enabled (GPIO%d, center=%.0f)", (int)SERVO_PWM_PIN,
                     SERVO_CENTER_DEG);
        }
    }
#endif

public:
    MyS3DiyBoard()
        : boot_button_(BOOT_BUTTON_GPIO),
          chat_button_(CHAT_BUTTON_GPIO),
          volume_up_button_(VOLUME_UP_BUTTON_GPIO),
          volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitializeOledI2c();
        auto oled = CreateOledDisplay();
        ESP_LOGI(TAG, "OLED display created (%s)", oled ? "ok" : "null");

        InitializeEyeSpiBus();
        auto eyes = CreateEyeDisplay();

        display_ = new CompositeDisplay(std::move(oled), std::move(eyes), OLED_SHOW_SUBTITLES);

        InitializeEyeStyle();
        RegisterEyeTools();
        InitializeButtons();
#if SERVO_ENABLED
        InitializeServo();
        RegisterServoTools();
#endif
        ESP_LOGI(TAG, "my-s3-diy board ready");
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
#if DUAL_MIC_ENABLED
        // Two INMP441 mics share SCK/WS/SD and are selected by their L/R pins.
        // ASR keeps the proven mono path; a low-priority worker uses the raw
        // stereo pair internally to print the bearing without blocking audio.
        static DualMicAudioCodec audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                             AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK,
                                             AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK,
                                             AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN,
                                             DUAL_MIC_DISTANCE_MM, DUAL_MIC_LEFT_GAIN);
        dual_mic_codec_ = &audio_codec;
        return &audio_codec;
#else
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                               AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK,
                                               AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK,
                                               AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
        return &audio_codec;
#endif
    }

    virtual Display* GetDisplay() override { return display_; }
};

DECLARE_BOARD(MyS3DiyBoard);
