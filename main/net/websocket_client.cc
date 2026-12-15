#include "net/websocket_client.h"

#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <esp_log.h>

#include "aw/WsClient.h"
#include "my_background.h"
#include "net/net_connector.h"
#include "net/net_util.h"

namespace {
const char* TAG = "NetWs";
constexpr int kConnectTimeoutMs = 10000;
}  // namespace

// Impl 只由后台线程触碰 aw::WsClient / NetConnector；
// 调用线程只读写原子标志和回调表（回调表在 Connect 之前设好）。
struct WebSocketClient::Impl {
    std::mutex mutex;
    NetConnector connector;
    std::unique_ptr<aw::WsClient> client;
    SemaphoreHandle_t opened{nullptr};
    std::atomic<bool> open{false};
    std::atomic<bool> disconnect_reported{false};
    std::string host_header;
    std::string path;
    std::vector<std::pair<std::string, std::string>> headers;

    std::function<void()> on_connected;
    std::function<void()> on_disconnected;
    std::function<void(const char*, size_t, bool)> on_data;
    std::function<void(const NetworkError&)> on_error;
    std::function<void(const char*, size_t)> on_ping;
    std::function<void(const char*, size_t)> on_pong;

    ~Impl() { Shutdown(); }

    void ReportDisconnected() {
        open.store(false, std::memory_order_release);
        if (disconnect_reported.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (on_disconnected) {
            on_disconnected();
        }
    }

    void Shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (client != nullptr) {
                client->Close();
                client.reset();
            }
            connector.Close();
        }
        ReportDisconnected();
        if (opened != nullptr) {
            xSemaphoreGive(opened);
        }
    }

    void SendNow(const std::string& payload, bool binary) {
        if (!open.load(std::memory_order_acquire) || client == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (client == nullptr) {
            return;
        }
        if (binary) {
            client->SendBinary(payload);
        } else {
            client->SendText(payload);
        }
    }
};

namespace {

struct WsSendTask {
    std::shared_ptr<WebSocketClient::Impl> impl;
    std::string payload;
    bool binary{false};
};

bool RunSend(void* arg) {
    auto* task = static_cast<WsSendTask*>(arg);
    task->impl->SendNow(task->payload, task->binary);
    delete task;
    return false;
}

void FreeSend(void* arg) { delete static_cast<WsSendTask*>(arg); }

struct WsCommandTask {
    std::shared_ptr<WebSocketClient::Impl> impl;
    enum class Kind { kPing, kShutdown } kind{Kind::kPing};
};

bool RunCommand(void* arg) {
    auto* task = static_cast<WsCommandTask*>(arg);
    if (task->kind == WsCommandTask::Kind::kPing) {
        std::lock_guard<std::mutex> lock(task->impl->mutex);
        if (task->impl->client != nullptr) {
            task->impl->client->Ping();
        }
    } else {
        task->impl->Shutdown();
    }
    delete task;
    return false;
}

void FreeCommand(void* arg) { delete static_cast<WsCommandTask*>(arg); }

}  // namespace

WebSocketClient::WebSocketClient() : impl_(std::make_shared<Impl>()) {
    impl_->opened = xSemaphoreCreateBinary();
}

WebSocketClient::~WebSocketClient() {
    auto impl = std::move(impl_);
    if (!impl) {
        return;
    }
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        impl->Shutdown();
        impl.reset();
    } else {
        // 把析构挪到后台线程：aw::WsClient 的回调也在那儿，串行化才安全
        auto* task = new WsCommandTask{impl, WsCommandTask::Kind::kShutdown};
        if (!MyBackground::GetInstance().Schedule("ws_close", RunCommand, FreeCommand, task)) {
            impl->Shutdown();
            delete task;
        }
    }
    if (impl_) {
        impl_.reset();
    }
}

void WebSocketClient::SetHeader(const char* key, const char* value) {
    if (key == nullptr || value == nullptr) {
        return;
    }
    impl_->headers.emplace_back(key, value);
}

void WebSocketClient::SetReceiveBufferSize(size_t size) { (void)size; }

bool WebSocketClient::IsConnected() const {
    return impl_ && impl_->open.load(std::memory_order_acquire);
}

NetworkResult<> WebSocketClient::Connect(const char* uri) {
    if (uri == nullptr) {
        return std::unexpected(NetworkError::InvalidArgument());
    }

    NetUrl parsed;
    if (!ParseNetUrl(uri, true, parsed)) {
        ESP_LOGE(TAG, "Invalid websocket uri: %s", uri);
        return std::unexpected(NetworkError::InvalidArgument());
    }

    auto& impl = *impl_;
    if (!impl.connector.Open(parsed.host, parsed.port, parsed.tls, kConnectTimeoutMs)) {
        ESP_LOGE(TAG, "Websocket connect failed: %s", impl.connector.LastError().c_str());
        return std::unexpected(parsed.tls ? NetworkError::TlsFailed()
                                          : NetworkError::ConnectFailed());
    }

    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        impl.client = std::make_unique<aw::WsClient>(impl.connector.transport(), parsed.host_header,
                                                    parsed.path, /*owns_transport=*/false);
        for (const auto& header : impl.headers) {
            impl.client->SetHeader(header.first, header.second);
        }

        Impl* raw = &impl;
        impl.client->OnEvent([raw](aw::WsClient&, aw::WsClientEvent event, const uint8_t* data,
                                   size_t len) {
            switch (event) {
                case aw::WsClientEvent::kOpen:
                    raw->disconnect_reported.store(false, std::memory_order_release);
                    raw->open.store(true, std::memory_order_release);
                    xSemaphoreGive(raw->opened);
                    if (raw->on_connected) {
                        raw->on_connected();
                    }
                    break;
                case aw::WsClientEvent::kClose:
                    raw->ReportDisconnected();
                    break;
                case aw::WsClientEvent::kText:
                    if (raw->on_data) {
                        raw->on_data(reinterpret_cast<const char*>(data), len, false);
                    }
                    break;
                case aw::WsClientEvent::kBinary:
                    if (raw->on_data) {
                        raw->on_data(reinterpret_cast<const char*>(data), len, true);
                    }
                    break;
                case aw::WsClientEvent::kPong:
                    if (raw->on_pong) {
                        raw->on_pong(reinterpret_cast<const char*>(data), len);
                    }
                    break;
                case aw::WsClientEvent::kError:
                    if (raw->on_error) {
                        raw->on_error(NetworkError::ProtocolError());
                    }
                    raw->ReportDisconnected();
                    break;
            }
        });
        impl.client->Start();
    }

    if (xSemaphoreTake(impl.opened, pdMS_TO_TICKS(kConnectTimeoutMs)) != pdTRUE ||
        !impl.open.load(std::memory_order_acquire)) {
        ESP_LOGE(TAG, "Websocket handshake failed: %s", uri);
        impl.Shutdown();
        return std::unexpected(NetworkError::ProtocolError());
    }

    ESP_LOGI(TAG, "Websocket connected: %s", uri);
    return {};
}

bool WebSocketClient::Send(const std::string& data) {
    return Send(data.data(), data.size(), false, true);
}

bool WebSocketClient::Send(const void* data, size_t len, bool binary, bool fin) {
    (void)fin;
    if (!impl_ || !impl_->open.load(std::memory_order_acquire)) {
        return false;
    }
    std::string payload(static_cast<const char*>(data), len);

    if (MyBackground::GetInstance().OnBackgroundThread()) {
        impl_->SendNow(payload, binary);
        return true;
    }

    auto* task = new WsSendTask{impl_, std::move(payload), binary};
    if (!MyBackground::GetInstance().Schedule("ws_send", RunSend, FreeSend, task)) {
        ESP_LOGW(TAG, "Failed to schedule websocket send");
        delete task;
        return false;
    }
    return true;
}

void WebSocketClient::Ping() {
    if (!impl_ || !impl_->open.load(std::memory_order_acquire)) {
        return;
    }
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->client != nullptr) {
            impl_->client->Ping();
        }
        return;
    }
    auto* task = new WsCommandTask{impl_, WsCommandTask::Kind::kPing};
    if (!MyBackground::GetInstance().Schedule("ws_ping", RunCommand, FreeCommand, task)) {
        delete task;
    }
}

bool WebSocketClient::SendPong(const void* data, size_t len) {
    (void)data;
    (void)len;
    // aw::WsClient 收到 Ping 会自己回 Pong（见 WsClient::ProcessFrame），
    // 上层不需要再补一次；这里保留接口以兼容协议层原写法。
    return true;
}

void WebSocketClient::Close() {
    if (!impl_) {
        return;
    }
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        impl_->Shutdown();
        return;
    }
    auto* task = new WsCommandTask{impl_, WsCommandTask::Kind::kShutdown};
    if (!MyBackground::GetInstance().Schedule("ws_close", RunCommand, FreeCommand, task)) {
        delete task;
    }
}

void WebSocketClient::OnConnected(std::function<void()> callback) {
    impl_->on_connected = std::move(callback);
}

void WebSocketClient::OnDisconnected(std::function<void()> callback) {
    impl_->on_disconnected = std::move(callback);
}

void WebSocketClient::OnData(std::function<void(const char*, size_t, bool)> callback) {
    impl_->on_data = std::move(callback);
}

void WebSocketClient::OnError(std::function<void(const NetworkError&)> callback) {
    impl_->on_error = std::move(callback);
}

void WebSocketClient::OnPing(std::function<void(const char*, size_t)> callback) {
    impl_->on_ping = std::move(callback);
}

void WebSocketClient::OnPong(std::function<void(const char*, size_t)> callback) {
    impl_->on_pong = std::move(callback);
}
