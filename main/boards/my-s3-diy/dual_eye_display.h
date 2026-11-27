#ifndef _MY_S3_DIY_DUAL_EYE_DISPLAY_H_
#define _MY_S3_DIY_DUAL_EYE_DISPLAY_H_

#include "display.h"
#include "eye_compositor.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <esp_lcd_panel_ops.h>

// Renders a single 240x240 eye frame and pushes it to both round panels.
//
// The two displays share one SPI bus (separate chip selects), so the frames are
// written one after the other. Text (status, subtitles) is NOT handled here -
// CompositeDisplay routes that to the OLED.
class DualEyeDisplay : public Display {
public:
    DualEyeDisplay(esp_lcd_panel_handle_t left, esp_lcd_panel_handle_t right, int width,
                   int height);
    ~DualEyeDisplay() override;

    // Only the emotion is rendered here; text goes to the OLED.
    bool SetEmotion(const char* emotion) override;
    bool SetEmotion(const char* emotion, int duration_ms);
    void SetStatus(const char*) override {}
    void SetChatMessage(const char*, const char*) override {}

    // Step 4 entry point: steering the pupils from the DOA bearing.
    void SetGazeAngle(float degrees);
    // Coarse state animation: idle / listening / thinking / speaking.
    void SetMode(EyeMode mode);
    // Debug / style switching, e.g. "dark" or "cute".
    bool SetStyle(const char* name);

    void SetBacklightPercent(int percent);

private:
    bool Lock(int timeout_ms = 0) override;
    void Unlock() override;

    static void RenderTaskEntry(void* arg);
    void RenderLoop();
    void RenderFrame();

    esp_lcd_panel_handle_t panels_[2] = {nullptr, nullptr};
    EyeCompositor compositor_;

    uint16_t* framebuffers_[2] = {nullptr, nullptr};
    int fb_index_ = 0;

    SemaphoreHandle_t lock_ = nullptr;
    TaskHandle_t task_ = nullptr;
};

#endif  // _MY_S3_DIY_DUAL_EYE_DISPLAY_H_
