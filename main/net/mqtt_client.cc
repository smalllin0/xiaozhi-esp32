#include "net/mqtt_client.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <sdkconfig.h>

#include "my_background.h"
#include "net/net_util.h"

namespace {
const char* TAG = "NetMqtt";
constexpr int kConnAckTimeoutMs = 10000;
}  // namespace

MqttClient::MqttClient() { state_sem_ = xSemaphoreCreateBinary(); }

MqttClient::~MqttClient() {
    on_connected_ = nullptr;
    on_disconnected_ = nullptr;
    on_message_ = nullptr;
    on_error_ = nullptr;
    if (!MyBackground::GetInstance().OnBackgroundThread()) {
        client_.Stop();
    }
    if (state_sem_ != nullptr) {
        vSemaphoreDelete(state_sem_);
        state_sem_ = nullptr;
    }
}

void MqttClient::StateThunk(void* ctx, my::MqttClient::State state) {
    auto* self = static_cast<MqttClient*>(ctx);
    switch (state) {
        case my::MqttClient::State::kConnected:
            ESP_LOGI(TAG, "MQTT state -> connected");
            self->connected_.store(true, std::memory_order_release);
            self->disconnect_reported_.store(false, std::memory_order_release);
            if (self->on_connected_) {
                self->on_connected_();
            }
            break;
        case my::MqttClient::State::kOffline:
        case my::MqttClient::State::kIdle:
            ESP_LOGW(TAG, "MQTT state -> %s",
                     state == my::MqttClient::State::kOffline ? "offline" : "idle");
            self->connected_.store(false, std::memory_order_release);
            if (!self->disconnect_reported_.exchange(true, std::memory_order_acq_rel)) {
                ESP_LOGW(TAG, "MQTT connection lost");
                if (self->on_disconnected_) {
                    self->on_disconnected_();
                }
            }
            break;
        case my::MqttClient::State::kConnecting:
            ESP_LOGI(TAG, "MQTT state -> connecting");
            break;
    }
    if (self->state_sem_ != nullptr) {
        xSemaphoreGive(self->state_sem_);
    }
}

void MqttClient::ConnackThunk(void* ctx, bool accepted, uint8_t code) {
    auto* self = static_cast<MqttClient*>(ctx);
    (void)self;
    if (accepted) {
        ESP_LOGI(TAG, "CONNACK accepted");
    } else {
        ESP_LOGE(TAG, "CONNACK refused, code=%u", static_cast<unsigned>(code));
    }
}

void MqttClient::MessageThunk(void* ctx, const char* topic, const uint8_t* payload, size_t len) {
    auto* self = static_cast<MqttClient*>(ctx);
    if (!self->on_message_) {
        return;
    }
    const std::string topic_text = topic != nullptr ? topic : "";
    const std::string payload_text(reinterpret_cast<const char*>(payload), len);
    ESP_LOGI(TAG, "MQTT message received: topic=%s len=%u", topic_text.c_str(),
             static_cast<unsigned>(len));
    self->on_message_(topic_text, payload_text);
}

void MqttClient::ErrorThunk(void* ctx, const char* message) {
    auto* self = static_cast<MqttClient*>(ctx);
    ESP_LOGE(TAG, "MQTT error: %s", message != nullptr ? message : "mqtt error");
    if (self->on_error_) {
        self->on_error_(message != nullptr ? message : "mqtt error");
    }
}

NetworkResult<> MqttClient::Connect(const std::string broker_address, int broker_port,
                                    const std::string client_id, const std::string username,
                                    const std::string password) {
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        ESP_LOGE(TAG, "MQTT connect must not run on the background task");
        return std::unexpected(NetworkError::InvalidArgument());
    }

    std::string ip;
    if (!ResolveIPv4(broker_address, ip)) {
        return std::unexpected(NetworkError::DnsFailed());
    }

    // my-mqtt 的 client_id/username/password 与 topic 共用同一个定长缓冲
    // （CONFIG_MY_MQTT_MAX_TOPIC_LEN，可存 N-1 字节），超长会被静默截断，
    // 服务端拿到被截断的凭据直接断连。这里挡在前面并明确报错。
    constexpr size_t kMaxField = CONFIG_MY_MQTT_MAX_TOPIC_LEN - 1;
    if (client_id.size() > kMaxField || username.size() > kMaxField ||
        password.size() > kMaxField) {
        ESP_LOGE(TAG, "MQTT 字段超长: client_id=%u user=%u pass=%u limit=%u",
                 static_cast<unsigned>(client_id.size()), static_cast<unsigned>(username.size()),
                 static_cast<unsigned>(password.size()), static_cast<unsigned>(kMaxField));
        return std::unexpected(NetworkError::InvalidArgument());
    }

    // MQTT over TLS 的习惯端口：8883（标准）、443（部分云端网关）
    const bool use_tls = (broker_port == 8883 || broker_port == 443);

    my::MqttClient::Config config;
    config.host = ip.c_str();
    config.port = static_cast<uint16_t>(broker_port);
    config.client_id = client_id.empty() ? nullptr : client_id.c_str();
    config.username = username.empty() ? nullptr : username.c_str();
    config.password = password.empty() ? nullptr : password.c_str();
    config.keep_alive = static_cast<uint16_t>(keep_alive_seconds_);
    config.clean_session = true;
    config.use_tls = use_tls;
    // SNI / 证书名校验用原域名，不用解析后的 IP
    config.tls_hostname = use_tls ? broker_address.c_str() : nullptr;

    ESP_LOGI(TAG, "Connecting MQTT %s(%s):%d%s client_id_len=%u user_len=%u pass_len=%u keep_alive=%d",
             broker_address.c_str(), ip.c_str(), broker_port, use_tls ? " (tls)" : "",
             static_cast<unsigned>(client_id.size()), static_cast<unsigned>(username.size()),
             static_cast<unsigned>(password.size()),
             static_cast<int>(keep_alive_seconds_));

    my::MqttClient::Events events;
    events.ctx = this;
    events.on_state = &MqttClient::StateThunk;
    events.on_connack = &MqttClient::ConnackThunk;
    events.on_message = &MqttClient::MessageThunk;
    events.on_error = &MqttClient::ErrorThunk;

    disconnect_reported_.store(true, std::memory_order_release);
    if (state_sem_ != nullptr) {
        xSemaphoreTake(state_sem_, 0);
    }

    if (!client_.Begin(config, events)) {
        ESP_LOGE(TAG, "MQTT Begin rejected");
        return std::unexpected(NetworkError::InvalidArgument());
    }

    const int64_t deadline = esp_timer_get_time() + int64_t{kConnAckTimeoutMs} * 1000;
    while (esp_timer_get_time() < deadline) {
        const auto state = client_.GetState();
        if (state == my::MqttClient::State::kConnected) {
            // 组件先写 state_ 再回调 on_state，connected_ 是在回调里才置位的；
            // 这里立刻置位，避免调用方紧接着 Subscribe/Publish 时看到 false。
            connected_.store(true, std::memory_order_release);
            return {};
        }
        if (state == my::MqttClient::State::kOffline) {
            ESP_LOGE(TAG, "MQTT connection rejected or lost");
            return std::unexpected(NetworkError::ConnectFailed());
        }
        if (state_sem_ != nullptr) {
            xSemaphoreTake(state_sem_, pdMS_TO_TICKS(200));
        }
    }

    ESP_LOGE(TAG, "MQTT connect timeout");
    client_.Stop();
    return std::unexpected(NetworkError::Timeout());
}

void MqttClient::Disconnect() {
    connected_.store(false, std::memory_order_release);
    disconnect_reported_.store(true, std::memory_order_release);
    client_.Stop();
}

bool MqttClient::Publish(const std::string topic, const std::string payload, int qos) {
    if (!client_.Connected()) {
        ESP_LOGW(TAG, "MQTT publish rejected: not connected (topic=%s)", topic.c_str());
        return false;
    }
    const bool ok = client_.Publish(topic.c_str(), payload.data(), payload.size(), static_cast<uint8_t>(qos));
    ESP_LOGI(TAG, "MQTT publish %s: topic=%s len=%u qos=%d", ok ? "queued" : "rejected",
             topic.c_str(), static_cast<unsigned>(payload.size()), qos);
    return ok;
}

bool MqttClient::Subscribe(const std::string topic, int qos) {
    if (!client_.Connected()) {
        ESP_LOGW(TAG, "MQTT subscribe rejected: not connected (topic=%s)", topic.c_str());
        return false;
    }
    const bool ok = client_.Subscribe(topic.c_str(), static_cast<uint8_t>(qos));
    ESP_LOGI(TAG, "MQTT subscribe %s: topic=%s qos=%d", ok ? "queued" : "rejected", topic.c_str(),
             qos);
    return ok;
}

bool MqttClient::Unsubscribe(const std::string topic) {
    if (!client_.Connected()) {
        return false;
    }
    return client_.Unsubscribe(topic.c_str());
}

bool MqttClient::IsConnected() { return client_.Connected(); }

void MqttClient::OnConnected(std::function<void()> callback) {
    on_connected_ = std::move(callback);
}

void MqttClient::OnDisconnected(std::function<void()> callback) {
    on_disconnected_ = std::move(callback);
}

void MqttClient::OnMessage(
    std::function<void(const std::string& topic, const std::string& payload)> callback) {
    on_message_ = std::move(callback);
}

void MqttClient::OnError(std::function<void(const std::string& error)> callback) {
    on_error_ = std::move(callback);
}
