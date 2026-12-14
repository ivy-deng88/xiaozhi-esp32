#ifndef _WEBSOCKET_PROTOCOL_H_
#define _WEBSOCKET_PROTOCOL_H_

#include "protocol.h"

#include <esp_timer.h>
#include <web_socket.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>

#include <atomic>
#include <memory>

#define WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT (1 << 0)

class WebsocketProtocol : public Protocol {
public:
    WebsocketProtocol();
    ~WebsocketProtocol();

    bool Start() override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;

private:
    // Establishes the WebSocket connection and completes the hello
    // handshake. On success hello_completed_ is set (by ParseServerHello)
    // and the connection is kept for standby reuse; callers decide whether
    // an audio channel opens on top of it.
    bool ConnectAndHello();
    void ScheduleReconnect();
    void TryReconnect();

    EventGroupHandle_t event_group_handle_;
    std::shared_ptr<WebSocket> websocket_;
    int version_ = 1;

    // Persistent-connection state. The socket + hello session live across
    // conversations (connected at Start(), kept across CloseAudioChannel)
    // so the server sees the device as online, MCP stays initialized, and
    // wake-up does not need a reconnect. audio_channel_open_ tracks the
    // conversation layer on top of that connection.
    bool hello_completed_ = false;
    bool audio_channel_open_ = false;
    bool keepalive_enabled_ = false;
    esp_timer_handle_t reconnect_timer_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

    void ParseServerHello(const cJSON* root);
    bool SendText(const std::string& text) override;
    std::string GetHelloMessage();
};

#endif
