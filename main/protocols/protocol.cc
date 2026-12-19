#include "protocol.h"
#include "assets.h"

#include <esp_log.h>

#include <new>
#include <utility>

#include "my_background.h"

#define TAG "Protocol"

namespace {

    // 投递到 MyBackground 的闭包容器。
    // new/delete 成对：ctx 的所有权只归 FreeBgFn —— 节点析构时调用一次，
    // 无论 RunBgFn 是否执行过（执行完返回 false 或被 Clear 取消都会析构）。
    // Schedule 失败时 TaskWrapper 未构造，由调用点自行 delete。
    struct BgFnContext {
        std::function<void()> fn;
    };

    // 后台任务体：执行闭包一次，返回 false 表示任务完成、不重排。
    bool RunBgFn(void* arg) {
        auto* ctx = static_cast<BgFnContext*>(arg);
        if (ctx->fn) {
            ctx->fn();
        }
        // 不能在这里 delete，否则 FreeBgFn 会二次释放
        return false;
    }

    // 节点析构时的释放回调（执行一次即可，不需要区分是否 Run 过）。
    void FreeBgFn(void* arg) { delete static_cast<BgFnContext*>(arg); }

}  // namespace

/// @brief 设置协议启动成功
OpResult ProtocolOk() { return OpResult{.ok = true}; }

/// @brief 设置协议错误
OpResult ProtocolFail(ProtocolError error, std::string message, std::string detail) {
    return OpResult{.ok = false,
                    .error = error,
                    .message = std::move(message),
                    .detail = std::move(detail)};
}


/// @brief 把传输层错误码归一到协议层语义，使上层不依赖具体传输实现。
ProtocolError ProtocolErrorFromNetwork(NetworkErrc code) {
    switch (code) {
        case NetworkErrc::Timeout:
            return ProtocolError::kTimeout;
        case NetworkErrc::DnsFailed:
        case NetworkErrc::ConnectFailed:
            return ProtocolError::kConnectFailed;
        case NetworkErrc::TlsFailed:
            return ProtocolError::kTlsFailed;
        case NetworkErrc::InvalidArgument:
        case NetworkErrc::NotInitialized:
        case NetworkErrc::NetworkUnavailable:
            return ProtocolError::kInvalidState;
        default:
            return ProtocolError::kProtocolError;
    }
}

Protocol::~Protocol() {
    // 先翻转存活标志：持有 AliveToken() 的在途回调随后 lock() 失败并跳过，
    // 避免对象析构过程中仍被定时器/网络线程访问。
    (*alive_) = false;
    // 静默丢弃在途操作，不发完成通知（析构时通知上层无意义且有野指针风险）。
    CancelAllOperations(false);
}

/// @brief 添加客户端能力
void Protocol::AddClientCapabilities(cJSON* root, bool include_text_font) 
{
    auto capability = Assets::GetInstance().text_font_capability();
    auto features = cJSON_AddObjectToObject(root, "features");
    if (features == nullptr) {
        return;
    }
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddBoolToObject(features, "mcp_20260728", true);
    cJSON_AddBoolToObject(features, "udp_probe", true);
#if CONFIG_USE_SERVER_AEC
    cJSON_AddBoolToObject(features, "aec", true);
#else
    cJSON_AddBoolToObject(features, "aec", false);
#endif
    cJSON_AddBoolToObject(features, "glyph_push", capability.glyph_push);

    if (!include_text_font || !capability.glyph_push) {
        return;
    }
    auto font = cJSON_AddObjectToObject(root, "text_font");
    if (font == nullptr) {
        return;
    }
    cJSON_AddStringToObject(font, "bundle", capability.bundle.c_str());
    cJSON_AddStringToObject(font, "charset", capability.charset.c_str());
    cJSON_AddNumberToObject(font, "size", capability.size);
    cJSON_AddNumberToObject(font, "bpp", capability.bpp);
}


/// @brief 订阅 json 消息
/// @note 设置回调，实际触发点在各协议实现中，且保证在 bg 线程
void Protocol::OnIncomingJson(std::function<void(const cJSON* root)> callback) 
{
    on_incoming_json_ = callback;
}

/// @brief 订阅音频数据
/// @note 设置回调，实际触发点在各协议实现中，且保证在 bg 线程
void Protocol::OnIncomingAudio(std::function<void(std::unique_ptr<AudioStreamPacket> packet)> callback) 
{
    on_incoming_audio_ = callback;
}

/// @brief 订阅音频通道打开事件
/// @note 设置回调，实际触发点在各协议实现中，且保证在 bg 线程
void Protocol::OnAudioChannelOpened(std::function<void()> callback) 
{
    on_audio_channel_opened_ = callback;
}

/// @brief 订阅音频通道关闭事件
/// @note 设置回调，实际触发点在各协议实现中，且保证在 bg 线程
void Protocol::OnAudioChannelClosed(std::function<void()> callback) 
{
    on_audio_channel_closed_ = callback;
}

/// @brief 订阅网络错误事件
/// @note 设置回调，实际触发点在各协议实现中，且保证在 bg 线程
void Protocol::OnNetworkError(std::function<void(const std::string& message)> callback) 
{
    on_network_error_ = callback;
}

/// @brief 订阅连接事件
/// @note 设置回调，实际触发点在各协议实现中，且保证在 bg 线程
void Protocol::OnConnected(std::function<void()> callback) { on_connected_ = callback; }

/// @brief 订阅断开连接事件
/// @note 设置回调，实际触发点在各协议实现中，且保证在 bg 线程
void Protocol::OnDisconnected(std::function<void()> callback) { on_disconnected_ = callback; }

/// @brief 开始一个异步操作，返回句柄
OperationHandle Protocol::BeginOperation(OpKind kind, OpDone done) 
{
    std::lock_guard<std::mutex> lock(ops_mutex_);
    auto handle = next_handle_++;
    // handle 回绕时跳过 0（0 保留为无效句柄）。
    if (next_handle_ == kInvalidOperation) {
        next_handle_ = 1;
    }
    ops_.emplace(handle, PendingOp{kind, std::move(done)});
    return handle;
}

/// @brief 完成一个异步操作。收口操作：从 ops_ 摘除并投递 done 到 bg。
///        返回 false 表示 handle 已失效（重复完成 / 已被取消）——这就是 one-shot 保证。
bool Protocol::CompleteOperation(OperationHandle handle, const OpResult& result) 
{
    if (handle == kInvalidOperation) {
        return false;
    }
    OpDone done;
    {
        std::lock_guard<std::mutex> lock(ops_mutex_);
        auto it = ops_.find(handle);
        // 找不到 handle：操作已被取消/已完成/被新操作顶替，丢弃这次完成。
        // 这一句即"one-shot + 防迟到回调"的核心保证。
        if (it == ops_.end()) {
            return false;
        }
        // 锁内移出 done 并 erase，回调放到锁外执行，避免持锁调用用户代码。
        done = std::move(it->second.done);
        ops_.erase(it);
    }
    if (done) {
        // 统一经 PostTask 回投 bg 线程执行，调用方无需关心完成发生在哪个线程。
        PostTask([done = std::move(done), result]() { done(result); });
    }
    return true;
}

/// @brief 失败一个异步操作
void Protocol::FailOperation(OperationHandle handle, ProtocolError error,
                             const std::string& message, const std::string& detail) {
    CompleteOperation(handle, ProtocolFail(error, message, detail));
}

/// @brief 取消一个操作
/// @param handle 操作句柄
void Protocol::CancelOperation(OperationHandle handle) 
{
    FailOperation(handle, ProtocolError::kCancelled, "operation cancelled");
}

/// @brief 取消所有挂起的操作
void Protocol::CancelAllOperations(bool notify) {
    std::vector<std::pair<OperationHandle, OpDone>> pending;
    {
        std::lock_guard<std::mutex> lock(ops_mutex_);
        if (notify) {
            for (auto& [handle, op] : ops_) {
                pending.emplace_back(handle, std::move(op.done));
            }
        }
        // 无论是否通知都清空表：后续迟到的完成都会因找不到 handle 被丢弃。
        ops_.clear();
    }
    if (!notify) {
        return;
    }
    for (auto& item : pending) {
        if (item.second) {
            auto result = ProtocolFail(ProtocolError::kCancelled, "operation cancelled");
            PostTask([done = std::move(item.second), result]() { done(result); });
        }
    }
}

void Protocol::CloseAudioChannelAsync(bool send_goodbye, OpDone done) {
    auto handle = BeginOperation(OpKind::kCloseAudio, std::move(done));
    // CloseAudioChannel 约定非阻塞，所以这里可以同步完成。
    CloseAudioChannel(send_goodbye);
    CompleteOperation(handle, ProtocolOk());
}

/// @brief 将一个任务投递到后台中运行，如果当前已经在后台中运行，则直接执行。
void Protocol::PostTask(std::function<void()> fn) {
    if (!fn) {
        return;
    }
    // 已在 bg 线程：直接执行。定时器/网络回调与 bg 内部调用共用这一入口，
    // 调用方无需判断当前线程，也不会"已是 bg 还多绕一次 Schedule"。
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        fn();
        return;
    }
    auto* ctx = new (std::nothrow) BgFnContext{std::move(fn)};
    if (ctx == nullptr) {
        return;
    }
    // Schedule 失败时由本函数负责释放（框架此时不会调用 FreeFn）。
    if (!MyBackground::GetInstance().Schedule("protocol_task", RunBgFn, FreeBgFn, ctx)) {
        delete ctx;
        ESP_LOGE(TAG, "Failed to schedule protocol task");
    }
}

/// @brief 查询是否有指定类型的操作在进行
bool Protocol::HasPendingOperation(OpKind kind) const 
{
    std::lock_guard<std::mutex> lock(ops_mutex_);
    for (const auto& item : ops_) {
        if (item.second.kind == kind) {
            return true;
        }
    }
    return false;
}


/// @brief 判断是否正在启动协议
bool Protocol::IsStarting() const { return HasPendingOperation(OpKind::kStart); }

/// @brief 判断是否正在打开音频通道
bool Protocol::IsAudioChannelOpening() const { return HasPendingOperation(OpKind::kOpenAudio); }

/// @brief 调用错误回调
void Protocol::SetError(const std::string& message) 
{
    error_occurred_ = true;
    if (on_network_error_ != nullptr) {
        on_network_error_(message);
    }
}

/// @brief 调用错误回调
void Protocol::SetError(const std::string& message, const std::string& detail) 
{
    if (detail.empty()) {
        SetError(message);
        return;
    }
    SetError(message + "\n" + detail);
}

/// @brief 发送打断说话事件
void Protocol::SendAbortSpeaking(AbortReason reason) 
{
    std::string message = "{\"session_id\":\"" + session_id_ + "\",\"type\":\"abort\"";
    if (reason == kAbortReasonWakeWordDetected) {
        message += ",\"reason\":\"wake_word_detected\"";
    }
    message += "}";
    SendText(message);
}

/// @brief 发送唤醒词检测到的事件
void Protocol::SendWakeWordDetected(const std::string& wake_word) 
{
    std::string json = "{\"session_id\":\"" + session_id_ +
                       "\",\"type\":\"listen\",\"state\":\"detect\",\"text\":\"" + wake_word +
                       "\"}";
    SendText(json);
}

/// @brief 发送开始监听消息
void Protocol::SendStartListening(ListeningMode mode) 
{
    std::string message = "{\"session_id\":\"" + session_id_ + "\"";
    message += ",\"type\":\"listen\",\"state\":\"start\"";
    if (mode == kListeningModeRealtime) {
        message += ",\"mode\":\"realtime\"";
    } else if (mode == kListeningModeAutoStop) {
        message += ",\"mode\":\"auto\"";
    } else {
        message += ",\"mode\":\"manual\"";
    }
    message += "}";
    SendText(message);
}

/// @brief 发送停止监听消息
void Protocol::SendStopListening() 
{
    std::string message =
        "{\"session_id\":\"" + session_id_ + "\",\"type\":\"listen\",\"state\":\"stop\"}";
    SendText(message);
}

/// @brief 发送 MCP 消息
void Protocol::SendMcpMessage(const std::string& payload) 
{
    std::string message =
        "{\"session_id\":\"" + session_id_ + "\",\"type\":\"mcp\",\"payload\":" + payload + "}";
    SendText(message);
}

/// @brief 判断是否超时
/// @note 距上次收包超过 120s 视为通道超时
bool Protocol::IsTimeout() const 
{
    const int kTimeoutSeconds = 120;
    auto now = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::seconds>(now - last_incoming_time_);
    bool timeout = duration.count() > kTimeoutSeconds;
    if (timeout) {
        ESP_LOGE(TAG, "Channel timeout %ld seconds", (long)duration.count());
    }
    return timeout;
}
