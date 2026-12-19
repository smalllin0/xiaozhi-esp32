#include "net/mqtt_client.h"

#include <esp_log.h>

#include <atomic>
#include <new>
#include <utility>

#include "my_background.h"
#include "net/net_util.h"

namespace {
    const char* TAG = "NetMqtt";
    constexpr uint32_t kDnsTaskStack = 4096;

    /// @brief 把组件的一次性连接结果映射成本工程错误
    NetworkError MapConnectResult(const my::MqttClient::ConnectResult& result) {
        if (result.connected) {
            return {};
        }
        // CONNACK 被拒：带上服务端返回码，便于定位凭据/配额问题
        if (result.connack_code != 0) {
            return NetworkError::ConnectFailed(result.connack_code);
        }
        return NetworkError::ConnectFailed();
    }
}  // namespace

MqttClient::MqttClient() = default;

MqttClient::~MqttClient() 
{
    // 断开时先收口未完成的连接，避免上层 OpDone 永远挂起
    WaitPtr pending;
    {
        std::lock_guard<std::mutex> lock(wait_mutex_);
        pending = std::move(pending_wait_);
    }
    if (pending) {
        pending->Fire(NetworkError::ServerDisconnected());
    }
    events_ = {};
    if (!MyBackground::GetInstance().OnBackgroundThread()) {
        client_.Stop();
    }
}

void MqttClient::DnsTaskFn(void* arg) 
{
    auto* ctx = static_cast<ConnectCtx*>(arg);
    if (!ResolveIPv4(ctx->host, ctx->ip)) {
        ctx->error = NetworkError::DnsFailed();
    }

    // 连接必须由 bg 线程发起：组件状态机只在 bg 上改，事件回调也在 bg 上跑。
    if (!MyBackground::GetInstance().Schedule("mqtt_begin", &MqttClient::RunBegin,
                                              &MqttClient::FreeBegin, ctx)) {
        // 投递失败：连接结果只能在这里收口（仍在 DNS task，done 由上层 PostTask 回流）
        auto done = std::move(ctx->done);
        auto error = ctx->error.code == NetworkErrc::Unknown ? NetworkError::NetworkUnavailable()
                                                             : ctx->error;
        delete ctx;
        if (done) {
            done(error);
        }
    }
    vTaskDelete(nullptr);
}

bool MqttClient::RunBegin(void* arg) 
{
    auto* ctx = static_cast<ConnectCtx*>(arg);
    ctx->self->BeginOnBackground(*ctx);
    // ctx 的所有权归 FreeBegin：RunFn 返回 false 后节点析构会调用它。
    // 这里再 delete 就是二次释放（tlsf_free: block already marked as free）。
    return false;
}

void MqttClient::FreeBegin(void* arg) 
{
    auto* ctx = static_cast<ConnectCtx*>(arg);
    auto done = std::move(ctx->done);
    delete ctx;
    if (done) {
        done(NetworkError::NetworkUnavailable());
    }
}

void MqttClient::BeginOnBackground(ConnectCtx& ctx) 
{
    auto wait = std::make_shared<ConnectWait>();
    wait->done = std::move(ctx.done);
    WaitPtr previous;
    {
        std::lock_guard<std::mutex> lock(wait_mutex_);
        previous = std::move(pending_wait_);
        pending_wait_ = wait;
    }
    // 上一次连接若还没收口，先在锁外通知上层，避免回调重入造成死锁
    if (previous) {
        previous->Fire(NetworkError::ServerDisconnected());
    }

    if (ctx.error.code != NetworkErrc::Unknown) {
        wait->Fire(ctx.error);
        return;
    }

    // my-mqtt 的 client_id/username/password 与 topic 共用同一个定长缓冲
    // （CONFIG_MY_MQTT_MAX_TOPIC_LEN，可存 N-1 字节），超长会被静默截断，
    // 服务端拿到被截断的凭据直接断连。这里挡在前面并明确报错。
    constexpr size_t kMaxField = CONFIG_MY_MQTT_MAX_TOPIC_LEN - 1;
    if (ctx.client_id.size() > kMaxField || ctx.username.size() > kMaxField ||
        ctx.password.size() > kMaxField) {
        ESP_LOGE(TAG, "MQTT 字段超长: client_id=%u user=%u pass=%u limit=%u",
                 static_cast<unsigned>(ctx.client_id.size()),
                 static_cast<unsigned>(ctx.username.size()),
                 static_cast<unsigned>(ctx.password.size()),
                 static_cast<unsigned>(kMaxField));
        wait->Fire(NetworkError::InvalidArgument());
        return;
    }

    const bool use_tls = (ctx.port == 8883 || ctx.port == 443);

    // 事件随连接一次性替换：组件回调与 BeginOnBackground 都在 bg 线程，无并发
    events_ = std::move(ctx.events);

    my::MqttClient::Config config;
    config.host = ctx.ip.c_str();
    config.port = static_cast<uint16_t>(ctx.port);
    config.client_id = ctx.client_id.empty() ? nullptr : ctx.client_id.c_str();
    config.username = ctx.username.empty() ? nullptr : ctx.username.c_str();
    config.password = ctx.password.empty() ? nullptr : ctx.password.c_str();
    config.keep_alive = static_cast<uint16_t>(keep_alive_seconds_);
    config.clean_session = true;
    config.use_tls = use_tls;
    // SNI / 证书名校验用原域名，不用解析后的 IP
    config.tls_hostname = use_tls ? ctx.host.c_str() : nullptr;

    ESP_LOGI(TAG,
             "Connecting MQTT %s(%s):%d%s client_id_len=%u user_len=%u pass_len=%u keep_alive=%d",
             ctx.host.c_str(), ctx.ip.c_str(), ctx.port, use_tls ? " (tls)" : "",
             static_cast<unsigned>(ctx.client_id.size()), static_cast<unsigned>(ctx.username.size()),
             static_cast<unsigned>(ctx.password.size()), static_cast<int>(keep_alive_seconds_));

    my::MqttClient::Events events;
    events.on_state = [this](my::MqttClient::State state) {
        switch (state) {
            case my::MqttClient::State::kConnected:
                ESP_LOGI(TAG, "MQTT state -> connected");
                connected_.store(true, std::memory_order_release);
                disconnect_reported_.store(false, std::memory_order_release);
                if (events_.on_connected) {
                    events_.on_connected();
                }
                break;
            case my::MqttClient::State::kOffline:
            case my::MqttClient::State::kIdle:
                ESP_LOGW(TAG, "MQTT state -> %s",
                         state == my::MqttClient::State::kOffline ? "offline" : "idle");
                connected_.store(false, std::memory_order_release);
                if (!disconnect_reported_.exchange(true, std::memory_order_acq_rel)) {
                    ESP_LOGW(TAG, "MQTT connection lost");
                    if (events_.on_disconnected) {
                        events_.on_disconnected();
                    }
                }
                break;
            case my::MqttClient::State::kConnecting:
                ESP_LOGI(TAG, "MQTT state -> connecting");
                break;
        }
    };
    events.on_connack = [](bool accepted, uint8_t code) {
        if (accepted) {
            ESP_LOGI(TAG, "CONNACK accepted");
        } else {
            ESP_LOGE(TAG, "CONNACK refused, code=%u", static_cast<unsigned>(code));
        }
    };
    events.on_message = [this](const char* topic, const uint8_t* payload, size_t len) {
        if (!events_.on_message) {
            return;
        }
        const std::string topic_text = topic != nullptr ? topic : "";
        const std::string payload_text(reinterpret_cast<const char*>(payload), len);
        ESP_LOGI(TAG, "MQTT message received: topic=%s len=%u", topic_text.c_str(),
                 static_cast<unsigned>(len));
        events_.on_message(topic_text, payload_text);
    };
    events.on_error = [this](const char* message) {
        ESP_LOGE(TAG, "MQTT error: %s", message != nullptr ? message : "mqtt error");
        if (events_.on_error) {
            events_.on_error(message != nullptr ? message : "mqtt error");
        }
    };
    // 一次性连接完成回调：由组件保证每次 Begin 只触发一次，wait->Fire 再做一层幂等
    events.on_connect_done = [wait](const my::MqttClient::ConnectResult& result) {
        if (!result.connected && result.reason != nullptr) {
            ESP_LOGE(TAG, "MQTT connect failed: %s (connack=%u)", result.reason,
                     static_cast<unsigned>(result.connack_code));
        }
        wait->Fire(MapConnectResult(result));
    };

    disconnect_reported_.store(true, std::memory_order_release);
    if (!client_.Begin(config, events)) {
        ESP_LOGE(TAG, "MQTT Begin rejected");
        wait->Fire(NetworkError::InvalidArgument());
    }
}

void MqttClient::ConnectAsync(const std::string broker_address, int broker_port,
                              const std::string client_id, const std::string username,
                              const std::string password, MqttEvents events, ConnectDone done) 
{
    if (broker_address.empty()) {
        if (done) {
            done(NetworkError::InvalidArgument());
        }
        return;
    }

    auto* ctx = new (std::nothrow) ConnectCtx();
    if (ctx == nullptr) {
        if (done) {
            done(NetworkError::NetworkUnavailable());
        }
        return;
    }
    ctx->self = shared_from_this();
    ctx->host = broker_address;
    ctx->port = broker_port;
    ctx->client_id = client_id;
    ctx->username = username;
    ctx->password = password;
    ctx->events = std::move(events);
    ctx->done = std::move(done);

    if (xTaskCreate(&MqttClient::DnsTaskFn, "mqtt_dns", kDnsTaskStack, ctx, 2, nullptr) != pdPASS) {
        auto done_fn = std::move(ctx->done);
        delete ctx;
        if (done_fn) {
            done_fn(NetworkError::NetworkUnavailable());
        }
    }
}

void MqttClient::Disconnect() 
{
    connected_.store(false, std::memory_order_release);
    disconnect_reported_.store(true, std::memory_order_release);
    WaitPtr pending;
    {
        std::lock_guard<std::mutex> lock(wait_mutex_);
        pending = std::move(pending_wait_);
    }
    if (pending) {
        pending->Fire(NetworkError::ServerDisconnected());
    }
    client_.Stop();
}

bool MqttClient::Publish(const std::string topic, const std::string payload, int qos) 
{
    if (!client_.Connected()) {
        ESP_LOGW(TAG, "MQTT publish rejected: not connected (topic=%s)", topic.c_str());
        return false;
    }
    // 借用 payload 绕过组件 8KB 上限：shared_ptr 保活到组件的 on_done 回调触发。
    // on_done 回传的 payload 指针固定为 buffer->data()，这里只关心生命周期，不使用它。
    auto buffer = std::make_shared<std::string>(payload);
    const bool ok = client_.PublishRef(topic.c_str(), buffer->data(), buffer->size(),
                                       [buffer](const void*) {}, static_cast<uint8_t>(qos));
    ESP_LOGI(TAG, "MQTT publish %s: topic=%s len=%u qos=%d", ok ? "queued" : "rejected",
             topic.c_str(), static_cast<unsigned>(payload.size()), qos);
    return ok;
}

bool MqttClient::Subscribe(const std::string topic, int qos) 
{
    if (!client_.Connected()) {
        ESP_LOGW(TAG, "MQTT subscribe rejected: not connected (topic=%s)", topic.c_str());
        return false;
    }
    const bool ok = client_.Subscribe(topic.c_str(), static_cast<uint8_t>(qos));
    ESP_LOGI(TAG, "MQTT subscribe %s: topic=%s qos=%d", ok ? "queued" : "rejected", topic.c_str(),
             qos);
    return ok;
}

bool MqttClient::Unsubscribe(const std::string topic) 
{
    if (!client_.Connected()) {
        return false;
    }
    return client_.Unsubscribe(topic.c_str());
}

bool MqttClient::IsConnected() { return client_.Connected(); }
