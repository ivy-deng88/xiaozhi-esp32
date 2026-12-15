#include "composite_display.h"

#include "assets/lang_config.h"
#include "dual_eye_display.h"

#include <display/oled_display.h>

#include <cstring>

namespace {

bool IsSystemRole(const char* role) { return role != nullptr && strcmp(role, "system") == 0; }

}  // namespace

CompositeDisplay::CompositeDisplay(std::unique_ptr<OledDisplay> oled,
                                   std::unique_ptr<DualEyeDisplay> eyes, bool show_subtitles)
    : oled_(std::move(oled)), eyes_(std::move(eyes)), show_subtitles_(show_subtitles) {
    lock_ = xSemaphoreCreateRecursiveMutex();
    // The OLED is the text surface, so it defines the reported geometry.
    if (oled_) {
        width_ = oled_->width();
        height_ = oled_->height();
    }
}

CompositeDisplay::~CompositeDisplay() {
    if (lock_ != nullptr) {
        vSemaphoreDelete(lock_);
        lock_ = nullptr;
    }
}

void CompositeDisplay::SetupUI() {
    Display::SetupUI();
    if (oled_) {
        oled_->SetupUI();
    }
}

void CompositeDisplay::SetStatus(const char* status) {
    if (oled_) {
        oled_->SetStatus(status);
    }
    if (eyes_ == nullptr || status == nullptr) {
        return;
    }

    // The application does not expose the device state as an enum to displays,
    // so use the status strings it already sets on every state transition.
    if (strcmp(status, Lang::Strings::LISTENING) == 0) {
        eyes_->SetMode(EyeMode::kListening);
    } else if (strcmp(status, Lang::Strings::SPEAKING) == 0) {
        eyes_->SetMode(EyeMode::kSpeaking);
    } else if (strcmp(status, Lang::Strings::STANDBY) == 0) {
        eyes_->SetMode(EyeMode::kIdle);
    }
    // Audio-active freeze: while TTS plays (SPEAKING status) the eyes hold
    // pose with no blink/wander renders - expression snap frames at
    // trigger moments still render (1 frame each), everything else is
    // static, so the eye task takes ~no CPU away from the audio chain.
    // Released on any other status (listening/idle/...).
    eyes_->SetFrozen(strcmp(status, Lang::Strings::SPEAKING) == 0);
}

void CompositeDisplay::ShowNotification(const char* notification, int duration_ms) {
    if (oled_) {
        oled_->ShowNotification(notification, duration_ms);
    }
}

void CompositeDisplay::SetChatMessage(const char* role, const char* content) {
    // Streaming user/assistant subtitles are deliberately kept off the OLED:
    // they are the high-frequency path that competes with the eye renderer.
    // System messages are rare and still useful for setup/error feedback.
    if (oled_ && (show_subtitles_ || IsSystemRole(role))) {
        oled_->SetChatMessage(role, content);
    }
}

void CompositeDisplay::RemoveChatMessage(const char* role, const char* content) {
    if (oled_ && (show_subtitles_ || IsSystemRole(role))) {
        oled_->RemoveChatMessage(role, content);
    }
}

void CompositeDisplay::ClearChatMessages() {
    if (oled_) {
        oled_->ClearChatMessages();
    }
}

bool CompositeDisplay::SetEmotion(const char* emotion) {
    if (eyes_) {
        return eyes_->SetEmotion(emotion);
    }
    return false;
}

bool CompositeDisplay::SetEmotion(const char* emotion, int duration_ms, float intensity) {
    if (eyes_ == nullptr) {
        return false;
    }
    if (duration_ms <= 0 && intensity < 0.0f) {
        return eyes_->SetEmotion(emotion);
    }
    return eyes_->SetEmotion(emotion, duration_ms, intensity);
}

void CompositeDisplay::SetFrozen(bool frozen) {
    if (eyes_) {
        eyes_->SetFrozen(frozen);
    }
}

void CompositeDisplay::SetTheme(Theme* theme) {
    current_theme_ = theme;
    if (oled_) {
        oled_->SetTheme(theme);
    }
}

void CompositeDisplay::UpdateStatusBar(bool update_all) {
    if (oled_) {
        oled_->UpdateStatusBar(update_all);
    }
}

void CompositeDisplay::SetPowerSaveMode(bool on) {
    if (oled_) {
        oled_->SetPowerSaveMode(on);
    }
}

bool CompositeDisplay::IsMonochrome() const {
    // Reported for the text surface (the OLED).
    return oled_ ? oled_->IsMonochrome() : true;
}

void CompositeDisplay::SetHideSubtitle(bool hide) {
    if (oled_) {
        oled_->SetHideSubtitle(hide);
    }
}

bool CompositeDisplay::Lock(int timeout_ms) {
    if (lock_ == nullptr) {
        return false;
    }
    TickType_t ticks = (timeout_ms <= 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(lock_, ticks) == pdTRUE;
}

void CompositeDisplay::Unlock() {
    if (lock_ != nullptr) {
        xSemaphoreGiveRecursive(lock_);
    }
}
