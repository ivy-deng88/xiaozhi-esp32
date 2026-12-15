#ifndef _MY_S3_DIY_COMPOSITE_DISPLAY_H_
#define _MY_S3_DIY_COMPOSITE_DISPLAY_H_

#include "display.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <memory>

class OledDisplay;
class DualEyeDisplay;

// A single Display that owns two physical screens:
//   - text (status, subtitles, notifications) -> 0.91" OLED
//   - emotions (the eyes)                     -> 2x GC9A01 round panels
class CompositeDisplay : public Display {
public:
    // show_subtitles=false keeps the OLED for status/system messages only.
    CompositeDisplay(std::unique_ptr<OledDisplay> oled, std::unique_ptr<DualEyeDisplay> eyes,
                     bool show_subtitles = false);
    ~CompositeDisplay() override;

    void SetupUI() override;

    void SetStatus(const char* status) override;
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    void SetChatMessage(const char* role, const char* content) override;
    void RemoveChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;
    bool SetEmotion(const char* emotion) override;
    bool SetEmotion(const char* emotion, int duration_ms, float intensity) override;
    void SetFrozen(bool frozen) override;
    void SetTheme(Theme* theme) override;
    void UpdateStatusBar(bool update_all = false) override;
    void SetPowerSaveMode(bool on) override;
    bool IsMonochrome() const override;
    void SetHideSubtitle(bool hide) override;

    DualEyeDisplay* eyes() { return eyes_.get(); }

private:
    bool Lock(int timeout_ms = 0) override;
    void Unlock() override;

    std::unique_ptr<OledDisplay> oled_;
    std::unique_ptr<DualEyeDisplay> eyes_;
    bool show_subtitles_ = false;
    SemaphoreHandle_t lock_ = nullptr;
};

#endif  // _MY_S3_DIY_COMPOSITE_DISPLAY_H_
