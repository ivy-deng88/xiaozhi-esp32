#ifndef _MY_S3_DIY_DUAL_EYE_DISPLAY_H_
#define _MY_S3_DIY_DUAL_EYE_DISPLAY_H_

#include "display.h"
#include "eye_compositor.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_io.h>

// Renders one 240x240 frame per eye and pushes them to the two round panels.
//
// The two displays share one SPI bus (separate chip selects), so the frames are
// written one after the other. The eyes are NOT identical copies any more:
// each panel gets its own frame so wink / squint / cross-eye asymmetry works.
// Text (status, subtitles) is NOT handled here - CompositeDisplay routes that
// to the OLED.
class DualEyeDisplay : public Display {
public:
    DualEyeDisplay(esp_lcd_panel_handle_t left, esp_lcd_panel_handle_t right, int width,
                   int height, esp_lcd_panel_io_handle_t left_io,
                   esp_lcd_panel_io_handle_t right_io);
    ~DualEyeDisplay() override;

    // Only the emotion is rendered here; text goes to the OLED.
    bool SetEmotion(const char* emotion) override;
    bool SetEmotion(const char* emotion, int duration_ms);
    bool SetEmotion(const char* emotion, int duration_ms, float intensity);
    void SetStatus(const char*) override {}
    void SetChatMessage(const char*, const char*) override {}

    // Step 4 entry point: steering the pupils from the DOA bearing.
    void SetGazeAngle(float degrees);
    // Coarse state animation: idle / listening / thinking / speaking.
    void SetMode(EyeMode mode);
    void SetFrozen(bool frozen);
    // Debug / style switching, e.g. "dark" or "cute".
    bool SetStyle(const char* name);

    void SetBacklightPercent(int percent);

private:
    enum class CommandType : uint8_t { kEmotion, kGaze, kMode, kFrozen, kStyle };
    struct Command {
        CommandType type;
        int duration_ms = 0;
        float value = 0.0f;
        float intensity = -1.0f;
        EyeMode mode = EyeMode::kIdle;
        bool enabled = false;
        const EyeStyle* style = nullptr;
        char emotion[48] = {};
    };

    bool Lock(int timeout_ms = 0) override;
    void Unlock() override;

    static void RenderTaskEntry(void* arg);
    void RenderLoop();
    void ApplyPendingCommands();
    static bool OnTransferDone(esp_lcd_panel_io_handle_t io,
                               esp_lcd_panel_io_event_data_t* event, void* context);
    bool WaitForTransfers();
    void FlushBlinkDiagnostics();
    void PrepareBlinkCache();
    // Returns true when the symmetric mirror fast path was taken.
    bool RenderFrame();

    esp_lcd_panel_handle_t panels_[2] = {nullptr, nullptr};
    esp_lcd_panel_io_handle_t panel_ios_[2] = {nullptr, nullptr};
    SemaphoreHandle_t transfer_done_[2] = {nullptr, nullptr};
    bool transfer_pending_[2] = {false, false};
    EyeCompositor compositor_;

    // [eye][double-buffer index]: two independent frames per tick, each
    // double-buffered so a buffer is never reused while its SPI DMA drains.
    uint16_t* framebuffers_[2][2] = {{nullptr, nullptr}, {nullptr, nullptr}};
    // Half-resolution scratch buffers (width/2) for conversation modes, where
    // full-res frames starve at priority 1 under AFE load and present
    // irregularly; quarter work presents on time, upscaled 2x nearest.
    uint16_t* half_fbs_[2] = {nullptr, nullptr};
    int fb_index_ = 0;

    SemaphoreHandle_t lock_ = nullptr;
    QueueHandle_t command_queue_ = nullptr;
    TaskHandle_t task_ = nullptr;

    // Temporary per-phase timing accumulators for the frame-time log
    // (RenderLoop prints and resets them every 120 frames).
    uint64_t dbg_us_[5] = {0, 0, 0, 0, 0};

    uint64_t last_fingerprint_ = 0;
    bool has_frame_ = false;
    uint32_t dbg_rendered_ = 0;

    // True once a full frame has been pushed; enables partial (changed-band)
    // pushes by comparing against the other parity buffer.
    bool have_prev_ = false;
    uint32_t dbg_rows_[2] = {0, 0};
    uint32_t frame_sequence_ = 0;
    uint32_t diagnostic_frames_ = 4;
    uint32_t transfer_errors_ = 0;
    int64_t last_present_us_ = 0;
    int64_t last_tick_us_ = 0;
    static constexpr unsigned kBlinkFineLevels = 17;
    static constexpr unsigned kBlinkCompactLevels = 9;
    uint16_t* blink_cache_ = nullptr;
    uint64_t blink_cache_key_ = 0;
    unsigned blink_cache_ready_ = 0;
    unsigned blink_cache_levels_ = 0;
    bool frame_cached_ = false;
    unsigned frame_cache_level_ = 0;
    // Bounded samples, printed after reopening so UART logging does not
    // consume time inside each animated frame. All durations are milliseconds.
    struct BlinkSample {
        uint32_t sequence;
        uint16_t tick_gap;
        uint16_t raster_left;
        uint16_t compose_right;
        uint16_t submit[2];
        uint16_t transfer_wait;
        uint16_t total;
        uint16_t gap;
        uint16_t openness;
        bool cached;
        uint8_t cache_level;
        uint8_t cache_levels;
    };
    BlinkSample blink_samples_[16] = {};
    unsigned blink_sample_count_ = 0;
    unsigned blink_samples_dropped_ = 0;
};

#endif  // _MY_S3_DIY_DUAL_EYE_DISPLAY_H_
