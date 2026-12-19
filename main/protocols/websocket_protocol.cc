#include "websocket_protocol.h"
#include "application.h"

#include "board.h"
#include "my_nvs.h"
#include "my_sysInfo.h"

#include <esp_log.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <cstring>
#include "assets/lang_config.h"

#define TAG "WS"

namespace {
    constexpr int64_t kHelloTimeoutUs = 10 * 1000 * 1000;
}

WebsocketProtocol::WebsocketProtocol() {
    hello_timer_ctx_ = HelloTimerCtx{this, AliveToken()};
    esp_timer_create_args_t args = {
        .callback = &WebsocketProtocol::HelloTimerThunk,
        .arg = &hello_timer_ctx_,
        .name = "ws_hello",
    };
    esp_timer_create(&args, &hello_timer_);
}

WebsocketProtocol::~WebsocketProtocol() {
    CancelAllOperations(false);
    if (hello_timer_ != nullptr) {
        esp_timer_stop(hello_timer_);
        esp_timer_delete(hello_timer_);
        hello_timer_ = nullptr;
    }
    websocket_.reset();
}

/// @brief 启动websocket协议
void WebsocketProtocol::StartAsync(OpDone done) {
    auto handle = BeginOperation(OpKind::kStart, std::move(done));
    CompleteOperation(handle, ProtocolOk());
}

/// @brief 发送音频数据
bool WebsocketProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) 
{
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }

    if (version_ == 2) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol2) + packet->payload.size());
        auto bp2 = (BinaryProtocol2*)serialized.data();
        bp2->version = htons(version_);
        bp2->type = 0;
        bp2->reserved = 0;
        bp2->timestamp = htonl(packet->timestamp);
        bp2->payload_size = htonl(packet->payload.size());
        memcpy(bp2->payload, packet->payload.data(), packet->payload.size());
        return websocket_->Send(serialized.data(), serialized.size(), true);
    } else if (version_ == 3) {
        std::string serialized;
        serialized.resize(sizeof(BinaryProtocol3) + packet->payload.size());
        auto bp3 = (BinaryProtocol3*)serialized.data();
        bp3->type = 0;
        bp3->reserved = 0;
        bp3->payload_size = htons(packet->payload.size());
        memcpy(bp3->payload, packet->payload.data(), packet->payload.size());
        return websocket_->Send(serialized.data(), serialized.size(), true);
    }
    return websocket_->Send(packet->payload.data(), packet->payload.size(), true);
}

/// @brief 发送文本消息
bool WebsocketProtocol::SendText(const std::string& text) 
{
    if (websocket_ == nullptr || !websocket_->IsConnected()) {
        return false;
    }
    if (!websocket_->Send(text)) {
        ESP_LOGE(TAG, "Failed to send text: %s", text.c_str());
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }
    return true;
}

/// @brief 音频通道是否打开
bool WebsocketProtocol::IsAudioChannelOpened() const 
{
    return websocket_ != nullptr && websocket_->IsConnected() && !error_occurred_ && !IsTimeout();
}

/// @brief 关闭音频通道，同时关闭底层websocket连接
void WebsocketProtocol::CloseAudioChannel(bool send_goodbye) 
{
    (void)send_goodbye;
    FinishOpen(ProtocolFail(ProtocolError::kCancelled, "audio channel closed"));
    if (websocket_ != nullptr) {
        websocket_->Close();
    }
}

/// @brief Hello定时器桥接
void WebsocketProtocol::HelloTimerThunk(void* arg) 
{
    auto* ctx = static_cast<HelloTimerCtx*>(arg);
    auto* self = ctx->self;
    auto alive = ctx->alive;
    self->PostTask([self, alive]() {
        if (auto token = alive.lock(); token && *token) {
            self->OnHelloTimeout();
        }
    });
}

/// @brief Hello超时回调
void WebsocketProtocol::OnHelloTimeout() 
{
    if (open_handle_ == kInvalidOperation) {
        return;
    }
    ESP_LOGE(TAG, "Failed to receive server hello");
    SetError(Lang::Strings::SERVER_TIMEOUT);
    FinishOpen(ProtocolFail(ProtocolError::kTimeout, "server hello timeout"));
}

/// @brief 根据结果结束打开操作
/// @note 成功时调用音频通道打开回调
void WebsocketProtocol::FinishOpen(const OpResult& result) 
{
    if (open_handle_ == kInvalidOperation) {
        return;
    }
    auto handle = open_handle_;
    open_handle_ = kInvalidOperation;
    if (hello_timer_ != nullptr) {
        esp_timer_stop(hello_timer_);
    }
    if (result.ok && on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }
    CompleteOperation(handle, result);
}

/// @brief 异步方式打开音频通道
/// @note 设置各类回调
void WebsocketProtocol::OpenAudioChannelAsync(OpDone done) 
{
    if (open_handle_ != kInvalidOperation) {
        CancelOperation(open_handle_);
        open_handle_ = kInvalidOperation;
    }
    auto handle = BeginOperation(OpKind::kOpenAudio, std::move(done));
    open_handle_ = handle;

    MyNVS settings("websocket", NVS_READONLY);
    std::string url = [&]() {
        std::string v;
        settings.read("url", v);
        return v;
    }();
    std::string token = [&]() {
        std::string v;
        settings.read("token", v);
        return v;
    }();
    int version = [&]() {
        int32_t v = 0;
        settings.read("version", v);
        return v;
    }();
    if (version != 0) {
        version_ = version;
    }
    error_occurred_ = false;

    auto network = Board::GetInstance().GetNetwork();
    websocket_ = network->CreateWebSocket(1);
    if (websocket_ == nullptr) {
        SetError(Lang::Strings::SERVER_NOT_CONNECTED, url);
        FinishOpen(ProtocolFail(ProtocolError::kOutOfMemory, "failed to create websocket"));
        return;
    }

    if (!token.empty()) {
        if (token.find(" ") == std::string::npos) {
            token = "Bearer " + token;
        }
        websocket_->SetHeader("Authorization", token.c_str());
    }
    websocket_->SetHeader("Protocol-Version", std::to_string(version_).c_str());
    websocket_->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    websocket_->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());

    auto weak = AliveToken();
    WebSocketEvents events;
    events.on_data = [this, weak](const char* data, size_t len, bool binary) {
        if (auto token = weak.lock(); !token || !*token) {
            return;
        }
        if (binary) {
            if (on_incoming_audio_ == nullptr) {
                return;
            }
            if (version_ == 2) {
                auto* bp2 = (BinaryProtocol2*)data;
                bp2->version = ntohs(bp2->version);
                bp2->type = ntohs(bp2->type);
                bp2->timestamp = ntohl(bp2->timestamp);
                bp2->payload_size = ntohl(bp2->payload_size);
                auto* payload = (uint8_t*)bp2->payload;
                on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                    .sample_rate = server_sample_rate_,
                    .frame_duration = server_frame_duration_,
                    .timestamp = bp2->timestamp,
                    .payload = std::vector<uint8_t>(payload, payload + bp2->payload_size)}));
            } else if (version_ == 3) {
                auto* bp3 = (BinaryProtocol3*)data;
                bp3->payload_size = ntohs(bp3->payload_size);
                auto* payload = (uint8_t*)bp3->payload;
                on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                    .sample_rate = server_sample_rate_,
                    .frame_duration = server_frame_duration_,
                    .timestamp = 0,
                    .payload = std::vector<uint8_t>(payload, payload + bp3->payload_size)}));
            } else {
                on_incoming_audio_(std::make_unique<AudioStreamPacket>(AudioStreamPacket{
                    .sample_rate = server_sample_rate_,
                    .frame_duration = server_frame_duration_,
                    .timestamp = 0,
                    .payload = std::vector<uint8_t>((uint8_t*)data, (uint8_t*)data + len)}));
            }
        } else {
            auto root = cJSON_ParseWithLength(data, len);
            if (root == nullptr) {
                return;
            }
            auto type = cJSON_GetObjectItem(root, "type");
            if (cJSON_IsString(type)) {
                if (strcmp(type->valuestring, "hello") == 0) {
                    ParseServerHello(root);
                } else if (on_incoming_json_ != nullptr) {
                    on_incoming_json_(root);
                }
            } else {
                ESP_LOGE(TAG, "Missing message type, data: %s", std::string(data, len).c_str());
            }
            cJSON_Delete(root);
        }
        last_incoming_time_ = std::chrono::steady_clock::now();
    };

    events.on_error = [this, weak](const NetworkError& error) {
        auto token = weak.lock();
        if (!token || !*token) {
            return;
        }
        SetError(Lang::Strings::SERVER_ERROR, error.ToString());
        FinishOpen(ProtocolFail(ProtocolErrorFromNetwork(error.code), error.ToString()));
    };

    events.on_disconnected = [this, weak]() {
        auto token = weak.lock();
        if (!token || !*token) {
            return;
        }
        ESP_LOGI(TAG, "Websocket disconnected");
        if (on_audio_channel_closed_ != nullptr) {
            on_audio_channel_closed_();
        }
        FinishOpen(ProtocolFail(ProtocolError::kServerDisconnected, "websocket disconnected"));
    };

    ESP_LOGI(TAG, "Connecting to websocket server: %s with version: %d", url.c_str(), version_);
    websocket_->ConnectAsync(url.c_str(), std::move(events),
                             [this, weak, handle, url](const NetworkError& error) {
        auto token = weak.lock();
        if (!token || !*token || handle != open_handle_) {
            return;
        }
        if (error != NetworkError{}) {
            ESP_LOGE(TAG, "Failed to connect to websocket server: %s", error.ToString().c_str());
            SetError(Lang::Strings::SERVER_NOT_CONNECTED, url);
            FinishOpen(ProtocolFail(ProtocolErrorFromNetwork(error.code), error.ToString()));
            return;
        }
        if (!SendText(GetHelloMessage())) {
            FinishOpen(ProtocolFail(ProtocolError::kProtocolError, "failed to send hello"));
            return;
        }
        if (hello_timer_ != nullptr) {
            esp_timer_start_once(hello_timer_, kHelloTimeoutUs);
        }
    });
}

std::string WebsocketProtocol::GetHelloMessage() {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", version_);
    AddClientCapabilities(root);
    cJSON_AddStringToObject(root, "transport", "websocket");
    cJSON* audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(root, "audio_params", audio_params);
    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str != nullptr ? json_str : "{}");
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

void WebsocketProtocol::ParseServerHello(const cJSON* root) {
    if (root == nullptr || open_handle_ == kInvalidOperation) {
        return;
    }
    auto transport = cJSON_GetObjectItem(root, "transport");
    if (!cJSON_IsString(transport) || strcmp(transport->valuestring, "websocket") != 0) {
        ESP_LOGE(TAG, "Unsupported transport in server hello");
        SetError(Lang::Strings::SERVER_ERROR);
        FinishOpen(ProtocolFail(ProtocolError::kServerRejected, "unsupported transport"));
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    if (cJSON_IsString(session_id)) {
        session_id_ = session_id->valuestring;
        ESP_LOGI(TAG, "Session ID: %s", session_id_.c_str());
    }
    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (cJSON_IsNumber(sample_rate)) {
            server_sample_rate_ = sample_rate->valueint;
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (cJSON_IsNumber(frame_duration)) {
            server_frame_duration_ = frame_duration->valueint;
        }
    }
    FinishOpen(ProtocolOk());
}
