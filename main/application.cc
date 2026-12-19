#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "mqtt_protocol.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>
#include <limits>

#define TAG "Application"

namespace {

std::string GetPeerJsonString(const cJSON* root, const char* key, size_t max_length = 1024) {
    auto item = cJSON_GetObjectItem(root, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return {};
    }
    size_t length = strnlen(item->valuestring, max_length + 1);
    if (length > max_length) {
        return {};
    }
    return std::string(item->valuestring, length);
}

uint64_t GetPeerJsonUint64(const cJSON* root, const char* key) {
    auto item = cJSON_GetObjectItem(root, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0) {
        return 0;
    }
    double max_value = static_cast<double>(std::numeric_limits<uint64_t>::max());
    if (item->valuedouble > max_value) {
        return 0;
    }
    return static_cast<uint64_t>(item->valuedouble);
}

}  // namespace

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);

    esp_timer_create_args_t tts_echo_tail_timer_args = {
        .callback =
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                xEventGroupSetBits(app->event_group_, MAIN_EVENT_TTS_ECHO_TAIL_DONE);
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "tts_echo_tail",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&tts_echo_tail_timer_args, &tts_echo_tail_timer_);
}

Application::~Application() {
    notify_player_.Stop();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    if (tts_echo_tail_timer_ != nullptr) {
        esp_timer_stop(tts_echo_tail_timer_);
        esp_timer_delete(tts_echo_tail_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    audio_service_.SetCallbacks(callbacks);

    // Load local fonts, images and speech models before starting the network. A pending
    // update must finish first: these resources can reference the partition being rewritten.
    {
        Settings settings("assets", false);
        if (settings.GetString("download_url").empty()) {
            CheckAssetsVersion();
        }
    }

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
    // Registration is complete here, so this is the only place the whole inventory exists.
    // It is logged because a server that accepts a bounded number of tools drops the rest
    // quietly: the only sign on this device was an alert at boot and a sad face, which is
    // easy to see and hard to connect to a tool list.
    mcp_server.LogToolInventory();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT |
        MAIN_EVENT_PROTOCOL_PENDING | MAIN_EVENT_TTS_ECHO_TAIL_DONE;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
            }
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
            }
            // 有音频在播时延迟的回 idle：tts stop 被吞时（播完无 stop）在这里兜底，
            // 避免一直卡在 Speaking。正常路径由 tts stop 处理（idle_after_tts_stop_）收尾。
            if (idle_after_tts_stop_ && GetDeviceState() == kDeviceStateSpeaking && !peer_speaking_ &&
                audio_service_.IsPlaybackIdle()) {
                idle_after_tts_stop_ = false;
                ESP_LOGI(TAG, "playback drained after deferred listen stop, going idle");
                SetDeviceState(kDeviceStateIdle);
            }
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
            if (tts_echo_tail_pending_ && GetDeviceState() == kDeviceStateListening &&
                listening_mode_ == kListeningModeRealtime) {
                // The decode queue is empty, but the speaker/amplifier still has
                // a short acoustic tail. Keep the uplink gate closed for a fixed
                // grace period; opening it here is what let the assistant's own
                // last syllable come back as "你" in ASR.
                StartTtsEchoTailGuard();
            }
        }

        if (bits & MAIN_EVENT_TTS_ECHO_TAIL_DONE) {
            // A new listening turn or a new TTS turn may have started while the
            // timer was pending; only release the gate if we are still in the
            // same realtime listening state.
            if (GetDeviceState() == kDeviceStateListening &&
                listening_mode_ == kListeningModeRealtime && audio_service_.IsPlaybackIdle()) {
                ESP_LOGI(TAG, "TTS echo tail done, opening uplink");
                audio_service_.SetUplinkMuted(false);
                audio_service_.SetUplinkVadGate(false);
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if ((bits & MAIN_EVENT_PROTOCOL_PENDING) && protocol_) {
            protocol_->ProcessPending();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
                    ++audio_send_fail_count_;
                    if (audio_send_fail_count_ == 1 || audio_send_fail_count_ % 10 == 0) {
                        ESP_LOGE(TAG, "SendAudio failed (count=%u), dropping queued packets",
                                 audio_send_fail_count_);
                    }
                    // Drop the remaining packets. Leaving them in the queue would
                    // stall the Opus codec task (it waits for queue space), which in
                    // turn deadlocks the whole audio input pipeline, as no new
                    // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();

            if (clock_ticks_ % 2 == 0 && GetDeviceState() == kDeviceStateListening) {
                ESP_LOGI(TAG, "Audio diag: proc=%d vad=%d send_q=%u sent=%u send_fail=%u",
                         audio_service_.IsAudioProcessorRunning(), audio_service_.IsVoiceDetected(),
                         (unsigned)audio_service_.GetSendQueueSize(),
                         (unsigned)audio_service_.GetSentPacketCount(),
                         (unsigned)audio_send_fail_count_);
            }

            if (clock_ticks_ % 2 == 0 && GetDeviceState() == kDeviceStateSpeaking && !peer_speaking_) {
                // Debug-level on purpose: this is per-2s during playback and
                // only needed when diagnosing stutter; the per-turn
                // "TTS turn summary" below stays at INFO.
                ESP_LOGD(TAG,
                         "Playback diag: push=%u drop_full=%u drop_gen=%u drop_ns=%u dec_q=%u pb_q=%u "
                         "dec_hwm=%u pb_hwm=%u played=%u max_dec_us=%u max_out_us=%u max_gap_ms=%u underrun=%u "
                         "push_gap_max=%u push_slow=%u push_wait_max=%u push_wait=%u",
                         (unsigned)(audio_service_.GetDecodePushCount() - speaking_push_mark_),
                         (unsigned)(audio_service_.GetDecodeDropFullCount() - speaking_drop_full_mark_),
                         (unsigned)(audio_service_.GetDecodeDropGenerationCount() - speaking_drop_gen_mark_),
                         (unsigned)(audio_service_.GetIncomingDropNotSpeakingCount() - speaking_drop_ns_mark_),
                         (unsigned)audio_service_.GetDecodeQueueSize(),
                         (unsigned)audio_service_.GetPlaybackQueueSize(),
                         (unsigned)audio_service_.GetDecodeQueueHwm(),
                         (unsigned)audio_service_.GetPlaybackQueueHwm(),
                         (unsigned)(audio_service_.GetPlaybackCount() - speaking_playback_mark_),
                         (unsigned)audio_service_.GetMaxDecodeUs(),
                         (unsigned)audio_service_.GetMaxOutputUs(),
                         (unsigned)audio_service_.GetMaxOutputGapMs(),
                         (unsigned)audio_service_.GetOutputUnderrunCount(),
                         (unsigned)audio_service_.GetMaxPushGapMs(),
                         (unsigned)audio_service_.GetPushGapSlowCount(),
                         (unsigned)audio_service_.GetMaxPushWaitMs(),
                         (unsigned)audio_service_.GetPushWaitCount());
            }

            // Realtime fallback: a Speaking turn that never receives one audio
            // frame is either a text-only reply or a lost stream. Without this
            // the state machine sits in Speaking, the uplink gate stays on and
            // the next phrase is never answered.
            //
            // A valid TTS stream can take much longer than 3 s to deliver its
            // first audio frame when the server is still waiting for the LLM.
            // Use a longer hard limit while "tts start" has been received, and
            // keep the short limit for text-only/lost turns with no TTS stream.
            if (GetDeviceState() == kDeviceStateSpeaking && !peer_speaking_ &&
                audio_service_.GetPlaybackCount() == speaking_playback_mark_) {
                const uint32_t elapsed_ms =
                    (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS) - speaking_since_ms_;
                const uint32_t limit_ms = tts_stream_active_ ? 15000 : 3000;
                if (elapsed_ms > limit_ms) {
                    tts_stream_active_ = false;
                    if (idle_after_tts_stop_) {
                        // Server already asked for idle (listen/stop) while
                        // this zero-audio turn was stuck in Speaking; honor
                        // it instead of dumping the user into Listening,
                        // where room echo becomes a phantom conversation.
                        idle_after_tts_stop_ = false;
                        ESP_LOGW(TAG, "no audio %u ms into Speaking, falling back to idle",
                                 (unsigned)elapsed_ms);
                        SetDeviceState(kDeviceStateIdle);
                    } else {
                        ESP_LOGW(TAG, "no audio %u ms into Speaking, falling back to listening",
                                 (unsigned)elapsed_ms);
                        SetDeviceState(kDeviceStateListening);
                    }
                }
            }

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
            }
        }
        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    // Protocol start may have already raised MAIN_EVENT_ERROR. Do not replace
    // that alert with the "ready" UI/sound — the main loop can process both
    // events back-to-back because the activation task is lower priority.
    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
    if (!has_error) {
        auto display = Board::GetInstance().GetDisplay();
        std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
    }

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    if (!has_error) {
        Schedule([this]() {
            // Play the success sound to indicate the device is ready
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    // "robot_2" is declared only by a board shipping its own pack: esp-vocat maps it to
    // neutral.eaf, and the rgb-matrix display special-cases the string. None of the shared
    // esp_emote_assets packs (320_240, 360_360, 1024_600) declares it, so on every board that
    // uses one this call fails, logs two errors and leaves whatever face was already up.
    // Fall back to an emotion all three packs do declare.
    if (!display->SetEmotion("robot_2")) {
        display->SetEmotion("neutral");
    }
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10;  // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        auto check = ota_->CheckVersion();
        if (!check) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            const auto& err = check.error();
            char error_message[160];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "%s", err.ToString().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "%s", err.Message());
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "%s", err.Message());
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay,
                     retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2;  // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10;  // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;  // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() { DismissAlert(); });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (GetDeviceState() == kDeviceStateSpeaking) {
            // Wait for decode-queue space instead of dropping the packet.
            // The server paces ~2100ms ahead and occasionally stalls then
            // bursts to catch up; dropping on a full queue turned those
            // bursts into missing 60ms holes (measured drop_full=5..31 per
            // discussion turn while the server reported starved=0).
            // Blocking the receive task applies TCP backpressure to the
            // sender, so bursts queue on the wire instead of being lost.
            // A decoder reset (generation change) still wakes the wait and
            // drops only across a reset boundary.
            audio_service_.PushPacketToDecodeQueue(std::move(packet), true);
        } else {
            audio_service_.NoteIncomingAudioDroppedNotSpeaking();
        }
    });

    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol_->OnAudioChannelClosed([this, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Schedule([this]() { EndPeerSpeech(false); });
        // Realtime mode keeps the uplink running while the server streams TTS,
        // so encoded frames can still be sitting in the send queue when the
        // server closes the session (the goodbye in the log arrives a few
        // hundred ms after the last spoken sentence). Leaving them there
        // raises MAIN_EVENT_SEND_AUDIO with a null UDP channel, which logs
        // SendAudio failed and drops them anyway.
        while (audio_service_.PopPacketFromSendQueue()) {
        }
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
        });
    });

    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
        if (strcmp(type->valuestring, "tts") != 0 && strcmp(type->valuestring, "llm") != 0) {
            ESP_LOGI(TAG, "Incoming JSON type: %s", type->valuestring);
        }
        if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles)]() mutable {
                StartNotification(std::move(url), std::move(subtitles));
            });
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                return;
            }
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this]() {
                    aborted_ = false;
                    tts_stream_active_ = true;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        // A stop that arrives before a single frame has been
                        // played is not the end of this reply. In realtime mode
                        // the server emits start/stop around the turn while the
                        // sentences are still streaming, and accepting that stop
                        // left the device in Listening: the listen-start that
                        // follows made the server drop the Opus stream, so the
                        // display kept printing sentences while the speaker went
                        // silent until the next reboot.
                        const uint32_t now_ms =
                            (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
                        if (!idle_after_tts_stop_ &&
                            audio_service_.GetPlaybackCount() == speaking_playback_mark_ &&
                            now_ms - speaking_since_ms_ < 2000) {
                            ESP_LOGW(TAG,
                                     "ignoring premature tts stop (no audio played, %u ms in)",
                                     (unsigned)(now_ms - speaking_since_ms_));
                            return;
                        }
                        if (peer_speaking_) {
                            // A peer turn is in progress on this device (the
                            // server sends our own trailing tts stop a few
                            // hundred ms after the peer start). Local audio
                            // never plays for a peer turn, so accepting the
                            // stop would drop us into Listening and open the
                            // mic/uplink on the peer's voice for the whole
                            // turn. Stay in the peer Speaking state instead.
                            tts_stream_active_ = false;
                            return;
                        }
                        {
                            const uint32_t now_ms =
                                (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
                            ESP_LOGI(TAG,
                                     "TTS turn summary: dur_ms=%u played=%u push=%u drop_full=%u drop_gen=%u "
                                     "drop_ns=%u dec_hwm=%u pb_hwm=%u max_dec_us=%u max_out_us=%u max_gap_ms=%u underrun=%u "
                                     "push_gap_max=%u push_slow=%u push_wait_max=%u push_wait=%u",
                                     (unsigned)(now_ms - speaking_since_ms_),
                                     (unsigned)(audio_service_.GetPlaybackCount() - speaking_playback_mark_),
                                     (unsigned)(audio_service_.GetDecodePushCount() - speaking_push_mark_),
                                     (unsigned)(audio_service_.GetDecodeDropFullCount() - speaking_drop_full_mark_),
                                     (unsigned)(audio_service_.GetDecodeDropGenerationCount() - speaking_drop_gen_mark_),
                                     (unsigned)(audio_service_.GetIncomingDropNotSpeakingCount() - speaking_drop_ns_mark_),
                                     (unsigned)audio_service_.GetDecodeQueueHwm(),
                                     (unsigned)audio_service_.GetPlaybackQueueHwm(),
                                     (unsigned)audio_service_.GetMaxDecodeUs(),
                                     (unsigned)audio_service_.GetMaxOutputUs(),
                                     (unsigned)audio_service_.GetMaxOutputGapMs(),
                                     (unsigned)audio_service_.GetOutputUnderrunCount(),
                                     (unsigned)audio_service_.GetMaxPushGapMs(),
                                     (unsigned)audio_service_.GetPushGapSlowCount(),
                                     (unsigned)audio_service_.GetMaxPushWaitMs(),
                                     (unsigned)audio_service_.GetPushWaitCount());
                        }
                        tts_stream_active_ = false;
                        if (idle_after_tts_stop_ ||
                            listening_mode_ == kListeningModeManualStop) {
                            // Server asked for idle via listen/stop (e.g. the
                            // discussion-stop notice just finished): honor it
                            // over the auto-listen default. Buffered audio
                            // keeps playing out; the mic assumptions of the
                            // Listening entry (uplink open) never happen.
                            idle_after_tts_stop_ = false;
                            CancelTtsEchoTailGuard();
                            tts_echo_tail_pending_ = false;
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            tts_echo_tail_pending_ = listening_mode_ == kListeningModeRealtime;
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp]() {
                        display->AddTextGlyphs(glyphs, bpp);
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                // 不再在这里根据 stt 自行打断。打断由服务端决定：只有白名单
                // 暂停词才发 tts stop。全双工下服务端会把回声也识别成一句 stt
                // （实测 "好的，你让丹丹和欣欣回去。"），设备一看到 stt 就停，
                // 服务端却还在继续推音频，状态就对不上了。
                Schedule([display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    display->AddTextGlyphs(glyphs, bpp);
                    display->SetChatMessage("user", message.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                // Optional extensions: "emotion_intensity" (0..100 percent,
                // or a 0..1 fraction) and "duration_ms". Absent fields keep
                // the display's per-expression defaults.
                float intensity = -1.0f;
                auto intensity_item = cJSON_GetObjectItem(root, "emotion_intensity");
                if (cJSON_IsNumber(intensity_item)) {
                    double v = intensity_item->valuedouble;
                    intensity = (float)(v > 1.0 ? v / 100.0 : v);
                    if (intensity < 0.0f) {
                        intensity = -1.0f;
                    } else if (intensity > 1.0f) {
                        intensity = 1.0f;
                    }
                }
                int duration_ms = 0;
                auto duration_item = cJSON_GetObjectItem(root, "duration_ms");
                if (cJSON_IsNumber(duration_item) && duration_item->valueint > 0) {
                    duration_ms = duration_item->valueint;
                }
                ESP_LOGI(TAG, "LLM emotion: %s", emotion->valuestring);
                Schedule([display, emotion_str = std::string(emotion->valuestring), duration_ms,
                          intensity]() {
                    display->SetEmotion(emotion_str.c_str(), duration_ms, intensity);
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "peer") == 0) {
            HandlePeerMessage(root);
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            CJsonStringUniquePtr root_json(cJSON_PrintUnformatted(root));
            ESP_LOGI(TAG, "Received custom message: %s", root_json ? root_json.get() : "");
            if (cJSON_IsObject(payload)) {
                CJsonStringUniquePtr payload_json(cJSON_PrintUnformatted(payload));
                if (payload_json) {
                    Schedule([this, display, payload_str = std::string(payload_json.get())]() {
                        display->SetChatMessage("system", payload_str.c_str());
                    });
                }
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else if (strcmp(type->valuestring, "listen") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (cJSON_IsString(state) && strcmp(state->valuestring, "stop") == 0) {
                // Server asks us to leave listening (e.g. a discussion ended):
                // stop the uplink and return to idle instead of staying in
                // listening and treating room echo as user input. The
                // preceding tts stop (same connection, sent first) has
                // already moved us to Listening, so this lands in that state.
                // Set the sticky flag too: if a notice turn ("讨论已停止")
                // is still to play after this, its tts stop must end in idle
                // rather than re-entering listening, otherwise both devices
                // stay in realtime listening and echo each other's TTS into
                // a fresh round of mutual dialogue.
                Schedule([this]() {
                    idle_after_tts_stop_ = true;
                    HandleStopListeningEvent();
                });
            }
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    protocol_->Start();
}

void Application::HandlePeerMessage(const cJSON* root) {
    auto state_item = cJSON_GetObjectItem(root, "state");
    if (!cJSON_IsString(state_item) || state_item->valuestring == nullptr) {
        ESP_LOGW(TAG, "Peer message has no state");
        return;
    }

    std::string action = state_item->valuestring;
    if (action != "start" && action != "sentence_start" && action != "stop" &&
        action != "abort") {
        ESP_LOGW(TAG, "Unknown peer state: %s", action.c_str());
        return;
    }

    std::string peer_id = GetPeerJsonString(root, "peer_id", 128);
    if (!peer_id.empty() && peer_id != SystemInfo::GetMacAddress() &&
        peer_id != Board::GetInstance().GetUuid()) {
        ESP_LOGD(TAG, "Ignoring peer message for another device");
        return;
    }

    std::string room_id = GetPeerJsonString(root, "room_id", 128);
    uint64_t turn_id = GetPeerJsonUint64(root, "turn_id");
    if (room_id.empty() || (action != "abort" && turn_id == 0)) {
        ESP_LOGW(TAG, "Ignoring invalid peer message: room=%s turn=%llu", room_id.c_str(),
                 static_cast<unsigned long long>(turn_id));
        return;
    }

    std::string speaker_id = GetPeerJsonString(root, "origin_device_id", 128);
    std::string speaker_name = GetPeerJsonString(root, "speaker_name", 64);
    if (speaker_name.empty()) {
        speaker_name = speaker_id.empty() ? "Peer" : speaker_id;
    }
    std::string text = GetPeerJsonString(root, "text", 2048);

    // Speaker emotion rides along on sentence_start so listeners can mirror
    // it while showing the subtitle. Same optional intensity encoding as
    // the "llm" message (0..100 percent, or a 0..1 fraction); absent keeps
    // the display's per-expression default.
    std::string peer_emotion = GetPeerJsonString(root, "emotion", 64);
    float peer_intensity = -1.0f;
    auto peer_intensity_item = cJSON_GetObjectItem(root, "emotion_intensity");
    if (cJSON_IsNumber(peer_intensity_item)) {
        double v = peer_intensity_item->valuedouble;
        peer_intensity = (float)(v > 1.0 ? v / 100.0 : v);
        if (peer_intensity < 0.0f) {
            peer_intensity = -1.0f;
        } else if (peer_intensity > 1.0f) {
            peer_intensity = 1.0f;
        }
    }

    std::vector<TextGlyph> glyphs;
    uint8_t bpp = 0;
    if (action == "sentence_start") {
        TextGlyphPayload::Parse(root, glyphs, bpp);
    }

    Schedule([this, action = std::move(action), room_id = std::move(room_id), turn_id,
              speaker_id = std::move(speaker_id), speaker_name = std::move(speaker_name),
              text = std::move(text), peer_emotion = std::move(peer_emotion),
              peer_intensity, glyphs = std::move(glyphs), bpp]() mutable {
        if (action == "start") {
            BeginPeerSpeech(room_id, turn_id, speaker_id, speaker_name);
        } else if (action == "sentence_start") {
            UpdatePeerSpeechText(room_id, turn_id, text, std::move(glyphs), bpp);
            if (!peer_emotion.empty()) {
                if (auto display = Board::GetInstance().GetDisplay()) {
                    display->SetEmotion(peer_emotion.c_str(), 0, peer_intensity);
                }
            }
        } else if (action == "stop") {
            if (IsCurrentPeerTurn(room_id, turn_id)) {
                EndPeerSpeech(false);
            }
        } else if (action == "abort") {
            if (IsCurrentPeerTurn(room_id, turn_id)) {
                EndPeerSpeech(true);
            }
        }
    });
}

void Application::BeginPeerSpeech(const std::string& room_id, uint64_t turn_id,
                                  const std::string& speaker_id,
                                  const std::string& speaker_name) {
    if (peer_speaking_) {
        EndPeerSpeech(false);
    }

    auto state = GetDeviceState();
    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = GetDeviceState();
    }
    if (state != kDeviceStateIdle && state != kDeviceStateListening &&
        state != kDeviceStateSpeaking) {
        ESP_LOGW(TAG, "Ignore peer speech start in state %s",
                 DeviceStateMachine::GetStateName(state));
        return;
    }

    peer_speaking_ = true;
    peer_room_id_ = room_id;
    peer_turn_id_ = turn_id;
    peer_speaker_id_ = speaker_id;
    peer_speaker_name_ = speaker_name;
    play_popup_on_listening_ = false;
    pending_listening_start_ = false;

    HideStartupWakeWordHint();

    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(peer_speaker_name_.c_str());
    display->SetEmotion("neutral");
    // Hold the eyes still while the peer speaks: realtime rasterization at
    // full frame rate saturates CPU1 (shared with AFE/opus) and reads as
    // trembling, and it leaves no headroom for our own next turn. Frozen
    // eyes still snap to mirrored expressions (sentence_start emotion).
    display->SetFrozen(true);
    std::string notice = "[" + peer_speaker_name_ + "]";
    display->SetChatMessage("system", notice.c_str());

    while (audio_service_.PopPacketFromSendQueue()) {
    }
    // No ResetDecoder here: a peer turn plays no local audio, and our own
    // previous turn's tail may still be queued in the decoder when the peer
    // start arrives (the server settles a turn by its send timeline +
    // 150ms grace, while up to ~300ms of audio can still be buffered here).
    // Resetting would audibly clip the end of our last sentence; letting the
    // queue drain naturally just overlaps the tail into the peer turn's
    // first fractions of a second, which is inaudible against the peer
    // speaking on their own device.

    if (state != kDeviceStateSpeaking) {
        SetDeviceState(kDeviceStateSpeaking);
    }
    // Apply regardless of the entry state: arriving from Listening (e.g. a
    // trailing tts stop won the race) would otherwise leave voice processing
    // and the uplink gate on, streaming the peer's voice to the server.
    ApplyPeerSpeakingPolicy();

    // Stop the server-side ASR for this session while the peer speaks: we
    // send no uplink audio during a peer turn, and an idle cloud ASR task
    // times out after ~23s (FunASR), after which the server's restart error
    // path closes the whole websocket session. A listen stop tears the ASR
    // task down cleanly instead. Wake-word detection stays on locally, and
    // HandleWakeWordDetectedEvent during a peer turn re-enters listening
    // (which sends listen start again) to take the turn back for the user.
    if (protocol_) {
        protocol_->SendStopListening();
    }

    ESP_LOGI(TAG, "Peer speech started: room=%s turn=%llu speaker=%s", room_id.c_str(),
             static_cast<unsigned long long>(turn_id), speaker_name.c_str());
}

void Application::UpdatePeerSpeechText(const std::string& room_id, uint64_t turn_id,
                                       const std::string& text, std::vector<TextGlyph>&& glyphs,
                                       uint8_t bpp) {
    if (!IsCurrentPeerTurn(room_id, turn_id) || text.empty()) {
        return;
    }

    auto display = Board::GetInstance().GetDisplay();
    display->AddTextGlyphs(glyphs, bpp);
    std::string message = peer_speaker_name_ + ": " + text;
    display->SetChatMessage("system", message.c_str());
}

void Application::EndPeerSpeech(bool aborted) {
    if (!peer_speaking_) {
        return;
    }

    ESP_LOGI(TAG, "Peer speech %s: room=%s turn=%llu speaker=%s", aborted ? "aborted" : "ended",
             peer_room_id_.c_str(), static_cast<unsigned long long>(peer_turn_id_),
             peer_speaker_name_.c_str());

    peer_speaking_ = false;
    peer_room_id_.clear();
    peer_turn_id_ = 0;
    peer_speaker_id_.clear();
    peer_speaker_name_.clear();

    while (audio_service_.PopPacketFromSendQueue()) {
    }
    audio_service_.ResetDecoder();
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.SetUplinkVadGate(false);
    audio_service_.EnableWakeWordDetection(true);

    auto display = Board::GetInstance().GetDisplay();
    display->SetChatMessage("system", "");
    display->SetFrozen(false);

    if (GetDeviceState() == kDeviceStateSpeaking) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::ApplyPeerSpeakingPolicy() {
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.SetUplinkVadGate(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    while (audio_service_.PopPacketFromSendQueue()) {
    }
}

bool Application::IsCurrentPeerTurn(const std::string& room_id, uint64_t turn_id) const {
    if (!peer_speaking_) {
        return false;
    }
    if (!room_id.empty() && room_id != peer_room_id_) {
        return false;
    }
    if (turn_id != 0 && turn_id != peer_turn_id_) {
        return false;
    }
    return true;
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (peer_speaking_) {
        EndPeerSpeech(false);
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error)
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();

    if (peer_speaking_) {
        EndPeerSpeech(false);
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() { ContinueOpenAudioChannel(kListeningModeManualStop); });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    } else if (state == kDeviceStateSpeaking && !peer_speaking_) {
        // 有音频正在播时（典型：讨论停止通知刚开始播，紧跟的 listen/stop
        // 到达）不要立刻进 idle 截断尾音：先记下播完回 idle，由 tts stop
        // 的正常路径收尾。无音频的卡死轮次仍立即进 idle（见下）。
        if (audio_service_.GetPlaybackCount() != speaking_playback_mark_ ||
            audio_service_.GetDecodeQueueSize() > 0) {
            idle_after_tts_stop_ = true;
            ESP_LOGI(TAG, "listen stop while Speaking with audio playing, deferring idle until tts stop");
            return;
        }
        // The preceding tts stop can be swallowed by the premature-stop
        // guard when a turn was canceled before producing any audio (server
        // discussion stop during LLM generation): we are stuck in Speaking
        // while the server already moved on. The listen stop is explicit,
        // so go idle now; buffered tail audio still plays out because the
        // decoder is not reset on this transition.
        ESP_LOGW(TAG, "listen stop while Speaking (no-audio turn?), going idle");
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (peer_speaking_) {
        // A human wakes the device during robot-robot dialogue. Stop treating
        // the peer as the active speaker and take the turn back for the user.
        EndPeerSpeech(false);
        BeginWakeWordInvoke(wake_word);
        return;
    }

    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening) {
            idle_after_tts_stop_ = false;
            protocol_->SendStartListening(GetDefaultListeningMode());
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    // Must run in the main task with the device in idle state
    audio_service_.EncodeWakeWord();

    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error), and
            // wake word detection is re-enabled by the idle state handler.
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    protocol_->SendWakeWordDetected(wake_word);
    // 唤醒成功进入聆听时播一个短提示音，否则用户喊完唤醒词后要等到回复
    // 才知道有没有收到（讨论中途唤醒停讨论时尤其明显）。与 #else 分支对齐，
    // 声音由 StartListeningAudio 在 EnableVoiceProcessing 后播放。
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;

    // A pending echo-tail release belongs to the previous TTS turn. Any state
    // transition (new wake word, new TTS, error, idle) supersedes it.
    if (new_state != kDeviceStateListening) {
        tts_echo_tail_pending_ = false;
    }
    CancelTtsEchoTailGuard();

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // Keep a just-raised network error visible. SetDeviceState(idle)
            // queues STATE_CHANGED after Alert(), and the idle handler would
            // otherwise wipe the status, emotion, and chat message.
            if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion(
                    "neutral");  // Then set emotion (wechat mode checks child count)
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            audio_service_.SetUplinkVadGate(false);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            // Keep the residue gate while TTS audio is still draining, and for
            // a short fixed window after the decode queue is empty. The speaker
            // and amplifier still have an acoustic tail after IsPlaybackIdle()
            // becomes true; opening immediately uploads that tail as speech.
            if (listening_mode_ == kListeningModeRealtime &&
                (tts_echo_tail_pending_ || !audio_service_.IsPlaybackIdle() ||
                 esp_timer_is_active(tts_echo_tail_timer_))) {
                audio_service_.SetUplinkVadGate(true);
                if (tts_echo_tail_pending_ && audio_service_.IsPlaybackIdle() &&
                    !esp_timer_is_active(tts_echo_tail_timer_)) {
                    StartTtsEchoTailGuard();
                }
            } else {
                audio_service_.SetUplinkVadGate(false);
            }

            // Make sure the audio processor is running
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateSpeaking:
            if (peer_speaking_) {
                display->SetStatus(peer_speaker_name_.c_str());
                display->SetEmotion("neutral");
                ApplyPeerSpeakingPolicy();
                break;
            }
            display->SetStatus(Lang::Strings::SPEAKING);
            // Sample the playback counter on entry: the premature-stop guard
            // and the no-audio fallback below both compare against it.
            speaking_playback_mark_ = audio_service_.GetPlaybackCount();
            speaking_since_ms_ = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
            speaking_push_mark_ = audio_service_.GetDecodePushCount();
            speaking_drop_full_mark_ = audio_service_.GetDecodeDropFullCount();
            speaking_drop_gen_mark_ = audio_service_.GetDecodeDropGenerationCount();
            speaking_drop_ns_mark_ = audio_service_.GetIncomingDropNotSpeakingCount();
            audio_service_.ResetPlaybackDiagMaxima();

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            } else {
                // Realtime keeps the uplink open so the user can talk over the
                // reply. The echo canceller works now that the playback
                // reference is scaled to the speaker level, and the gate drops
                // every frame below UPLINK_MIN_RMS_DURING_PLAYBACK, so only a
                // real utterance gets through.
                audio_service_.SetUplinkVadGate(true);
            }
            audio_service_.ResetDecoder();
            break;
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::ShowStartupWakeWordHint() {
    // A coalesced activation/state event can queue another idle UI cleanup.
    // Wait for it before adding the hint, or ClearChatMessages() would erase it.
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        ESP_LOGI(TAG, "Startup wake word hint skipped (state=%d, wake word running=%d, error=%d)",
                 static_cast<int>(state), wake_word_running, !last_error_message_.empty());
        return;
    }

    const auto wake_words = audio_service_.GetWakeWords();
    std::string words;
    for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
        if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
            continue;
        }
        if (!words.empty()) {
            words += " / ";
        }
        words += *it;
    }
    if (words.empty()) {
        ESP_LOGW(TAG, "Startup wake word hint skipped: no available wake words");
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        ESP_LOGE(TAG, "Startup wake word hint skipped: invalid message template");
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    ESP_LOGI(TAG, "Startup wake word hint: %s", message.c_str());
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    // A conversation or alert may have replaced the hint while its timer was running.
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StartTtsEchoTailGuard() {
    tts_echo_tail_pending_ = false;
    if (tts_echo_tail_timer_ == nullptr) {
        return;
    }
    esp_timer_stop(tts_echo_tail_timer_);
    audio_service_.SetUplinkMuted(true);
    // 400 ms covers the speaker tail and the AEC reference delay. It used to be
    // 1200 ms, which hard-muted the beginning of a reply spoken right after the
    // assistant stopped (measured: "我想听三只小猪的故事" arrived as
    // "小猪的故事。"). The server keeps its own 3 s text guard, so the few tail
    // frames that get through are filtered there.
    ESP_ERROR_CHECK(esp_timer_start_once(tts_echo_tail_timer_, 400 * 1000));
    ESP_LOGI(TAG, "TTS echo tail guard started (400 ms)");
}

void Application::CancelTtsEchoTailGuard() {
    if (tts_echo_tail_timer_ != nullptr) {
        esp_timer_stop(tts_echo_tail_timer_);
    }
    audio_service_.SetUplinkMuted(false);
}

void Application::StartListeningAudio() {
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening) {
        ESP_LOGW(TAG, "StartListeningAudio skipped: state is not listening");
        return;
    }

    ESP_LOGI(TAG, "StartListeningAudio: enable voice processing");
    // Send the start listening command
    protocol_->SendStartListening(listening_mode_);
    audio_service_.EnableVoiceProcessing(true);

    ConfigureWakeWordForListening();

    // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    audio_service_.ReleaseWakeWordResources();
    while (audio_service_.PopPacketFromSendQueue()) {
        // Discard microphone audio left over from a previous conversation.
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        });

    if (!started) {
        ESP_LOGE(TAG, "Failed to start notification playback");
        StopNotification();
    }
}

void Application::StopNotification() {
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    StopNotification();
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    tts_stream_active_ = false;
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    // User explicitly entered listening (wake word / button): a fresh
    // conversation intent overrides any pending server idle request.
    idle_after_tts_stop_ = false;
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);  // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::ResetProtocol() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}
