#ifndef _WEBSOCKET_PROTOCOL_H_
#define _WEBSOCKET_PROTOCOL_H_

#include "protocol.h"
#include "net/network_interface.h"
#include <esp_timer.h>

/// @brief 通信协议（websocket实现）
class WebsocketProtocol : public Protocol {
public:
    WebsocketProtocol();
    ~WebsocketProtocol() override;

    bool Start() = delete;  // 使用 StartAsync()

    void StartAsync(OpDone done = nullptr) override;
    void OpenAudioChannelAsync(OpDone done = nullptr) override;
    void CloseAudioChannel(bool send_goodbye = true) override;

    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool IsAudioChannelOpened() const override;

private:
    std::shared_ptr<WebSocket> websocket_;
    int version_ = 1;

    OperationHandle     open_handle_{kInvalidOperation};
    esp_timer_handle_t  hello_timer_{nullptr};              // 心跳定时器

    struct HelloTimerCtx {
        WebsocketProtocol* self;
        std::weak_ptr<std::atomic<bool>> alive;
    } hello_timer_ctx_;

    static void HelloTimerThunk(void* arg);
    void OnHelloTimeout();
    void FinishOpen(const OpResult& result);

    void ParseServerHello(const cJSON* root);
    bool SendText(const std::string& text) override;
    std::string GetHelloMessage();
};

#endif
