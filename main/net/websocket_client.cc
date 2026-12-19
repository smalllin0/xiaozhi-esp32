#include "net/websocket_client.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include <esp_log.h>
#include <esp_timer.h>

#include "aw/WsClient.h"
#include "my_background.h"
#include "net/net_connector.h"
#include "net/net_util.h"

namespace {
    const char* TAG = "NetWs";
    constexpr int kConnectTimeoutMs = 10000;
    constexpr uint32_t kDnsTaskStack = 4096;
}  // namespace

// 把任意 lambda 投递到 bg 的通用包装（MyBackground 的 RunFn 是裸函数指针）
namespace {
    struct BgLambda {
        std::function<void()> fn;
    };
    bool RunBgLambda(void* arg) {
        auto* task = static_cast<BgLambda*>(arg);
        task->fn();
        // 所有权归 FreeBgLambda（RunFn 返回 false 后节点析构时调用一次）
        return false;
    }
    void FreeBgLambda(void* arg) { delete static_cast<BgLambda*>(arg); }

    bool PostBg(std::function<void()> fn, const char* name) {
        auto* task = new (std::nothrow) BgLambda{std::move(fn)};
        if (task == nullptr) {
            return false;
        }
        if (!MyBackground::GetInstance().Schedule(name, RunBgLambda, FreeBgLambda, task)) {
            delete task;
            return false;
        }
        return true;
    }

    void PostConnectDone(WebSocket::ConnectDone done, NetworkError error) {
        if (!done) {
            return;
        }
        PostBg([done = std::move(done), error]() { done(error); }, "ws_conn_done");
    }
}  // namespace

// Impl 只由后台线程触碰 aw::WsClient / NetConnector；
// 调用线程只读写原子标志、generation 和 mutex 保护的回调表 / pending_wait。
struct WebSocketClient::Impl : std::enable_shared_from_this<Impl> {
    /// @brief 一次连接的一次性收口状态（shared_ptr 保活，fired 保证 done 只调一次）
    struct ConnectState {
        WebSocket::ConnectDone done;
        uint64_t generation{0};
        std::atomic<bool> fired{false};

        void Fire(const NetworkError& error) {
            if (fired.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            if (done) {
                done(error);
            }
        }
    };
    using WaitPtr = std::shared_ptr<ConnectState>;

    std::mutex mutex;
    NetConnector connector;
    std::unique_ptr<aw::WsClient> client;
    std::atomic<bool> open{false};
    std::atomic<bool> connect_in_progress{false};
    std::atomic<bool> disconnect_reported{false};
    std::atomic<uint64_t> generation{0};  // 每次连接自增；回调据此丢弃过期结果
    std::string host_header;
    std::string path;
    std::vector<std::pair<std::string, std::string>> headers;

    WebSocketEvents events;  ///< 连接事件，随 ConnectAsync 一次性传入

    WaitPtr pending_wait;  // mutex 保护

    // 连接超时：esp_timer 回调在定时器任务上，PostTask 回 bg 再收口
    esp_timer_handle_t connect_timer{nullptr};
    struct TimerCtx {
        std::weak_ptr<Impl> self;
        std::atomic<uint64_t> generation{0};
    } timer_ctx;

    Impl() = default;
    ~Impl() {
        if (connect_timer != nullptr) {
            esp_timer_stop(connect_timer);
            esp_timer_delete(connect_timer);
            connect_timer = nullptr;
        }
        Shutdown();
    }

    bool IsCurrent(const WaitPtr& wait) const 
    {
        return wait && wait->generation == generation.load(std::memory_order_acquire);
    }

    /// @brief 统一收口：停超时、复位标志、一次性回调上层
    void FinishConnect(const WaitPtr& wait, const NetworkError& error) 
    {
        if (connect_timer != nullptr) {
            esp_timer_stop(connect_timer);
        }
        connect_in_progress.store(false, std::memory_order_release);
        WaitPtr current;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (pending_wait == wait) {
                current = std::move(pending_wait);
            }
        }
        (current ? current : wait)->Fire(error);
    }

    void OnConnectTimeout(uint64_t gen) 
    {
        if (gen != generation.load(std::memory_order_acquire)) {
            return;
        }
        WaitPtr wait;
        {
            std::lock_guard<std::mutex> lock(mutex);
            wait = pending_wait;
        }
        if (!wait || wait->fired.load(std::memory_order_acquire)) {
            return;
        }
        FinishConnect(wait, NetworkError::Timeout());
        CloseConnection();
    }

    /// @brief DNS 完成、投递回 bg 后：发起建链 + WS 握手
    void BeginConnect(const WaitPtr& wait, const NetUrl& parts, const ip_addr_t& ip, const NetworkError& dns_error) 
    {
        if (!IsCurrent(wait)) {
            return;
        }
        if (dns_error.code != NetworkErrc::Unknown) {
            FinishConnect(wait, dns_error);
            return;
        }

        timer_ctx.self = weak_from_this();
        timer_ctx.generation.store(wait->generation, std::memory_order_release);
        if (connect_timer != nullptr) {
            esp_timer_start_once(connect_timer, kConnectTimeoutMs * 1000);
        }

        std::weak_ptr<Impl> weak = weak_from_this();
        connector.OpenAsync(parts.host, 
                            ip, 
                            parts.port, 
                            parts.tls,
                            [weak, wait, parts](net::ITransport* transport, const NetworkError& error) {
                                if (auto impl = weak.lock()) {
                                    impl->OnTransportReady(wait, parts, transport, error);
                                }
                            });
    }

    /// @brief 底层建链完成（OnReady/OnFail 已在 bg 线程），接下来发起 WS 握手
    void OnTransportReady(const WaitPtr& wait, const NetUrl& parts, net::ITransport* transport, const NetworkError& error) 
    {
        if (!IsCurrent(wait)) {
            return;
        }
        if (error.code != NetworkErrc::Unknown || transport == nullptr) {
            FinishConnect(wait, error.code != NetworkErrc::Unknown
                                    ? error : NetworkError::ConnectFailed());
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            client = std::make_unique<aw::WsClient>(transport, parts.host_header, parts.path,
                                                    /*owns_transport=*/false);
            for (const auto& header : headers) {
                client->SetHeader(header.first, header.second);
            }
            std::weak_ptr<Impl> weak = weak_from_this();
            client->OnEvent([weak, wait](aw::WsClient&, aw::WsClientEvent event,
                                         const uint8_t* data, size_t len) {
                if (auto impl = weak.lock()) {
                    impl->OnWsEvent(wait, event, data, len);
                }
            });
            client->Start();
        }
    }

    void OnWsEvent(const WaitPtr& wait, aw::WsClientEvent event, const uint8_t* data, size_t len) 
    {
        switch (event) {
            case aw::WsClientEvent::kOpen:
                if (wait->fired.load(std::memory_order_acquire)) {
                    break;
                }
                disconnect_reported.store(false, std::memory_order_release);
                open.store(true, std::memory_order_release);
                // 保持原顺序：先通知 on_connected，再收口 ConnectAsync 的 done
                if (events.on_connected) {
                    events.on_connected();
                }
                FinishConnect(wait, NetworkError{});
                break;
            case aw::WsClientEvent::kClose:
                ReportDisconnected();
                break;
            case aw::WsClientEvent::kText:
                if (events.on_data) {
                    events.on_data(reinterpret_cast<const char*>(data), len, false);
                }
                break;
            case aw::WsClientEvent::kBinary:
                if (events.on_data) {
                    events.on_data(reinterpret_cast<const char*>(data), len, true);
                }
                break;
            case aw::WsClientEvent::kPong:
                if (events.on_pong) {
                    events.on_pong(reinterpret_cast<const char*>(data), len);
                }
                break;
            case aw::WsClientEvent::kError:
                if (!wait->fired.load(std::memory_order_acquire)) {
                    FinishConnect(wait, NetworkError::ProtocolError());
                } else if (events.on_error) {
                    events.on_error(NetworkError::ProtocolError());
                }
                ReportDisconnected();
                break;
        }
    }

    void ReportDisconnected() 
    {
        open.store(false, std::memory_order_release);
        if (disconnect_reported.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (events.on_disconnected) {
            events.on_disconnected();
        }
    }

    /// @brief 只关底层的 client / connector，不动 pending_wait
    void CloseConnection() 
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (client != nullptr) {
                client->Close();
                client.reset();
            }
            connector.Close();
        }
        ReportDisconnected();
    }

    void Shutdown() 
    {
        if (connect_timer != nullptr) {
            esp_timer_stop(connect_timer);
        }
        generation.fetch_add(1, std::memory_order_acq_rel);
        connect_in_progress.store(false, std::memory_order_release);
        WaitPtr wait;
        {
            std::lock_guard<std::mutex> lock(mutex);
            wait = std::move(pending_wait);
        }
        if (wait) {
            wait->Fire(NetworkError::ServerDisconnected());
        }
        CloseConnection();
    }

    void SendNow(const std::string& payload, bool binary) 
    {
        if (!open.load(std::memory_order_acquire)) {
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

    static void ConnectTimerThunk(void* arg) 
    {
        auto* ctx = static_cast<TimerCtx*>(arg);
        auto weak = ctx->self;
        const auto gen = ctx->generation.load(std::memory_order_acquire);
        PostBg(
            [weak, gen]() {
                if (auto self = weak.lock()) {
                    self->OnConnectTimeout(gen);
                }
            },
            "ws_conn_timeout");
    }
};

namespace {

    /// @brief DNS task 的参数；task 结束后所有权转给 bg 的 lambda
    struct ConnectCtx {
        std::shared_ptr<WebSocketClient::Impl> impl;
        WebSocketClient::Impl::WaitPtr wait;
        NetUrl parts;
        ip_addr_t ip{};
        NetworkError error;
    };

    void DnsTaskFn(void* arg) 
    {
        auto* ctx = static_cast<ConnectCtx*>(arg);
        if (!ResolveIPv4(ctx->parts.host, ctx->ip)) {
            ctx->error = NetworkError::DnsFailed();
        }
        auto impl = ctx->impl;
        if (!PostBg([ctx]() {
                    ctx->impl->BeginConnect(ctx->wait, ctx->parts, ctx->ip, ctx->error);
                    delete ctx;
                },
                "ws_begin")) 
        {
            // 投递失败：只能在这里收口（done 由 PostConnectDone 回流 bg）
            auto wait = ctx->wait;
            const auto error = ctx->error.code != NetworkErrc::Unknown
                                ? ctx->error : NetworkError::NetworkUnavailable();
            delete ctx;
            impl->connect_in_progress.store(false, std::memory_order_release);
            wait->Fire(error);
        }
        vTaskDelete(nullptr);
    }

    struct WsSendTask {
        std::shared_ptr<WebSocketClient::Impl> impl;
        std::string payload;
        bool binary{false};
    };
    bool RunSend(void* arg) {
        auto* task = static_cast<WsSendTask*>(arg);
        task->impl->SendNow(task->payload, task->binary);
        // 所有权归 FreeSend，不能在这里 delete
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
        // 所有权归 FreeCommand，不能在这里 delete
        return false;
    }
    void FreeCommand(void* arg) { delete static_cast<WsCommandTask*>(arg); }

}  // namespace

WebSocketClient::WebSocketClient() : impl_(std::make_shared<Impl>()) 
{
    impl_->timer_ctx.self = impl_;
    esp_timer_create_args_t args = {
        .callback = &Impl::ConnectTimerThunk,
        .arg = &impl_->timer_ctx,
        .name = "ws_conn",
    };
    esp_timer_create(&args, &impl_->connect_timer);
}

WebSocketClient::~WebSocketClient() 
{
    auto impl = std::move(impl_);
    if (!impl) {
        return;
    }
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        impl->Shutdown();
    } else {
        auto* task = new (std::nothrow) WsCommandTask{impl, WsCommandTask::Kind::kShutdown};
        if (task == nullptr) {
            impl->Shutdown();
            return;
        }
        if (!MyBackground::GetInstance().Schedule("ws_close", RunCommand, FreeCommand, task)) {
            impl->Shutdown();
            delete task;
        }
    }
}

void WebSocketClient::SetHeader(const char* key, const char* value) 
{
    if (key == nullptr || value == nullptr) {
        return;
    }
    impl_->headers.emplace_back(key, value);
}

void WebSocketClient::SetReceiveBufferSize(size_t size) { (void)size; }

bool WebSocketClient::IsConnected() const 
{
    return impl_ && impl_->open.load(std::memory_order_acquire);
}

void WebSocketClient::ConnectAsync(const char* uri, WebSocketEvents events, ConnectDone done) 
{
    if (uri == nullptr) {
        PostConnectDone(std::move(done), NetworkError::InvalidArgument());
        return;
    }
    NetUrl parts;
    if (!ParseNetUrl(uri, true, parts)) {
        ESP_LOGE(TAG, "Invalid websocket uri: %s", uri);
        PostConnectDone(std::move(done), NetworkError::InvalidArgument());
        return;
    }
    if (!impl_ || impl_->connect_in_progress.exchange(true, std::memory_order_acq_rel)) {
        PostConnectDone(std::move(done), NetworkError::InvalidArgument());
        return;
    }

    auto impl = impl_;
    // 事件随连接一次性替换；在的 bg 单线程上写，回调也在 bg 读，无并发
    impl->events = std::move(events);
    auto wait = std::make_shared<Impl::ConnectState>();
    wait->done = std::move(done);

    Impl::WaitPtr previous;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        previous = std::move(impl->pending_wait);
        impl->pending_wait = wait;
    }
    const auto gen = impl->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    wait->generation = gen;
    if (previous) {
        previous->Fire(NetworkError::ServerDisconnected());
    }

    auto* ctx = new (std::nothrow) ConnectCtx{impl, wait, parts};
    if (ctx == nullptr) {
        impl->FinishConnect(wait, NetworkError::NetworkUnavailable());
        return;
    }
    if (xTaskCreate(&DnsTaskFn, "ws_dns", kDnsTaskStack, ctx, 2, nullptr) != pdPASS) {
        delete ctx;
        impl->FinishConnect(wait, NetworkError::NetworkUnavailable());
    }
}

bool WebSocketClient::Send(const std::string& data) 
{
    return Send(data.data(), data.size(), false, true);
}

bool WebSocketClient::Send(const void* data, size_t len, bool binary, bool fin) 
{
    (void)fin;
    if (!impl_ || !impl_->open.load(std::memory_order_acquire)) {
        return false;
    }
    std::string payload(static_cast<const char*>(data), len);

    if (MyBackground::GetInstance().OnBackgroundThread()) {
        impl_->SendNow(payload, binary);
        return true;
    }

    auto* task = new (std::nothrow) WsSendTask{impl_, std::move(payload), binary};
    if (task == nullptr) {
        return false;
    }
    if (!MyBackground::GetInstance().Schedule("ws_send", RunSend, FreeSend, task)) {
        ESP_LOGW(TAG, "Failed to schedule websocket send");
        delete task;
        return false;
    }
    return true;
}

void WebSocketClient::Ping() 
{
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
    auto* task = new (std::nothrow) WsCommandTask{impl_, WsCommandTask::Kind::kPing};
    if (task != nullptr &&
        !MyBackground::GetInstance().Schedule("ws_ping", RunCommand, FreeCommand, task)) {
        delete task;
    }
}

bool WebSocketClient::SendPong(const void* data, size_t len) 
{
    (void)data;
    (void)len;
    return true;
}

void WebSocketClient::Close() 
{
    if (!impl_) {
        return;
    }
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        impl_->Shutdown();
        return;
    }
    auto* task = new (std::nothrow) WsCommandTask{impl_, WsCommandTask::Kind::kShutdown};
    if (task != nullptr &&
        !MyBackground::GetInstance().Schedule("ws_close", RunCommand, FreeCommand, task)) {
        delete task;
    }
}
