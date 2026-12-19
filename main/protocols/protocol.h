#ifndef PROTOCOL_H
#define PROTOCOL_H

// 通信协议层：对上层（Application）暴露统一接口，对下封装 WebSocket / MQTT 两种传输。
//
// 线程模型（非常重要，改动前务必先读）：
//   - 所有"可能会等待"的入口一律异步：StartAsync / OpenAudioChannelAsync /
//     CloseAudioChannelAsync，结果通过 OpDone 回调给出，不在调用线程里阻塞。
//   - 完成回调统一投递回 MyBackground 单线程执行（见 PostTask），因此业务回调
//     和协议状态都只在 bg 线程访问，无需加锁。
//   - 唯一例外是 ops_ 表：定时器/网络线程也会碰它，用 ops_mutex_ 保护。
//   - 任何从非 bg 线程进来的回调（定时器、底层连接完成）都必须先 PostTask 回流，
//     并用 AliveToken() 防止对象销毁后的 use-after-free。

#include <cJSON.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "net/network_error.h"

/// @brief 一帧音频数据，由协议层解析/解密后交给上层解码播放
struct AudioStreamPacket {
    int sample_rate = 0;            // 采样率，来自 server hello
    int frame_duration = 0;         // 帧时长(ms)
    uint32_t timestamp = 0;         // 时间戳，用于服务端 AEC
    uint32_t playback_id = 0;       // 
    uint32_t media_position_ms = 0; // 
    std::vector<uint8_t> payload;   // opus 数据（已解密）
};

/// @brief 二进制协议 v2 帧头：带 version/type/timestamp，字段均为网络序
struct BinaryProtocol2 {
    uint16_t version;       // 协议版本
    uint16_t type;          // 消息类型 (0: OPUS, 1: JSON)
    uint32_t reserved;      // Reserved for future use
    uint32_t timestamp;     // 时间戳 ms(used for server-side AEC)
    uint32_t payload_size;  // 载荷大小
    uint8_t payload[];      // 载荷
} __attribute__((packed));

/// @brief 二进制协议 v3 帧头：只有 type/payload_size，更精简
struct BinaryProtocol3 {
    uint8_t type;           // 消息类型
    uint8_t reserved;       // Reserved for future use
    uint16_t payload_size;  // 载荷大小
    uint8_t payload[];      // 载荷
} __attribute__((packed));

/// @brief 打断原因
enum AbortReason { kAbortReasonNone, kAbortReasonWakeWordDetected };

/// @brief 监听模式
enum ListeningMode {
    kListeningModeAutoStop,
    kListeningModeManualStop,
    kListeningModeRealtime      // 需要 AEC 支持
};

/// @brief 协议层异步操作错误
/// @note 比底层的 NetworkErrc 更贴近业务，跨传输(WebSocket/MQTT)统一语义
enum class ProtocolError {
    kNone,
    kInvalidState,          // 配置/状态不合法（如 endpoint 为空）
    kConnectFailed,         // TCP / DNS 连接失败
    kTlsFailed,             // TLS 握手失败
    kTimeout,               // 超时（如 server hello 未按时到达、UDP probe 失败）
    kProtocolError,         // 协议内容错误（如 hello 字段非法、transport 不匹配）
    kServerRejected,        // 服务端拒绝
    kServerDisconnected,    // 服务端主动断开
    kCancelled,             // 操作被显式取消（含被新操作顶替）
    kNotConnected,
    kOutOfMemory,           // 创建 websocket / mqtt / udp 客户端失败
};

/// @brief 一次异步操作的结果
/// @note 用结构化结果替代"bool + 全局错误串"，调用方可精确区分失败原因
struct OpResult {
    bool ok{false};
    ProtocolError error{ProtocolError::kNone};
    std::string message;    // 面向用户的简述（通常来自 Lang::Strings）
    std::string detail;     // 面向日志的底层细节（如 NetworkError::ToString()）
};

/// @brief 异步操作句柄，用于取消操作、以及校验迟到回调是否仍属于当前操作
/// @note 0 保留为"无效句柄"，表示当前没有该类型在途操作
using OperationHandle = uint32_t;
constexpr OperationHandle kInvalidOperation = 0;

/// @brief 构造/转换 OpResult 的辅助函数
OpResult ProtocolOk();
OpResult ProtocolFail(ProtocolError error, std::string message, std::string detail = {});
ProtocolError ProtocolErrorFromNetwork(NetworkErrc code);  // NetworkErrc → ProtocolError

/// @brief 通信协议层抽象
/// @note 可能等待的入口全部异步，完成回调统一投递到 MyBackground。
class Protocol {
public:
    /// @brief 操作完成回调；const 引用保证一次完成可被多次观察而不拷贝
    using OpDone = std::function<void(const OpResult&)>;

    virtual ~Protocol();

    /// @brief 向 hello 报文写入客户端能力（mcp / aec / udp_probe / 字库等）
    static void AddClientCapabilities(cJSON* root, bool include_text_font = true);

    inline int server_sample_rate() const { return server_sample_rate_; }
    inline int server_frame_duration() const { return server_frame_duration_; }
    inline const std::string& session_id() const { return session_id_; }

    // ---- 事件订阅：注册回调，协议在对应事件发生时于 bg 线程调用 ----
    void OnIncomingAudio(std::function<void(std::unique_ptr<AudioStreamPacket> packet)> callback);
    void OnIncomingJson(std::function<void(const cJSON* root)> callback);
    void OnAudioChannelOpened(std::function<void()> callback);
    void OnAudioChannelClosed(std::function<void()> callback);
    void OnNetworkError(std::function<void(const std::string& message)> callback);
    void OnConnected(std::function<void()> callback);
    void OnDisconnected(std::function<void()> callback);

    // ---- 异步生命周期入口：立即返回，结果经 done 回调 ----
    virtual void StartAsync(OpDone done = nullptr) = 0;
    virtual void OpenAudioChannelAsync(OpDone done = nullptr) = 0;

    /// @brief 同步关闭入口；实现必须非阻塞（不做网络等待）
    virtual void CloseAudioChannel(bool send_goodbye = true) = 0;
    /// @brief 异步关闭入口；基类默认先同步关闭再立即完成
    virtual void CloseAudioChannelAsync(bool send_goodbye = true, OpDone done = nullptr);

    /// @brief 取消单个在途操作，其 done 会收到 kCancelled
    void CancelOperation(OperationHandle handle);
    /// @brief 取消全部在途操作；notify=true 时逐个回调 kCancelled
    /// @note ResetProtocol 用 true，让上层能感知"操作作废"；析构用 false 避免回调野指针
    void CancelAllOperations(bool notify = false);

    // ---- 状态查询（只读、非阻塞）----
    virtual bool IsStarting() const;
    virtual bool IsAudioChannelOpening() const;
    virtual bool IsAudioChannelOpened() const = 0;

    /// @brief 发送一帧音频；返回是否成功入队（非"对方已收到"）
    virtual bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) = 0;
    /// @brief 由主循环驱动的周期性工作（MQTT 的 UDP probe 在这里非阻塞推进）
    virtual void ProcessPending() {}

    // ---- 控制面消息发送：最终都落到子类的 SendText ----
    void SendWakeWordDetected(const std::string& wake_word);
    void SendStartListening(ListeningMode mode);
    void SendStopListening();
    void SendAbortSpeaking(AbortReason reason);
    void SendMcpMessage(const std::string& message);

protected:

    /// @brief 操作类型
    enum class OpKind : uint8_t { 
        kStart,         // 启动协议
        kOpenAudio,     // 打开音频通道
        kCloseAudio     // 关闭音频通道
    };

    /// @brief 登记一个操作，分配 handle 并保存 done；返回句柄供取消/校验
    OperationHandle BeginOperation(OpKind kind, OpDone done);

    
    /// @brief 收口操作：从 ops_ 摘除并投递 done 到 bg。
    ///        返回 false 表示 handle 已失效（重复完成 / 已被取消）——这就是 one-shot 保证。
    bool CompleteOperation(OperationHandle handle, const OpResult& result);
    void FailOperation(OperationHandle handle, ProtocolError error, const std::string& message,
                       const std::string& detail = {});

    /// @brief 把任务切回 MyBackground：已在 bg 则同步执行，否则 Schedule 入队
    /// @note 定时器线程 / 网络回调线程必须经此回流后再碰协议状态
    void PostTask(std::function<void()> fn);

    bool HasPendingOperation(OpKind kind) const;
    /// @brief 存活令牌：跨线程回调先 lock() 成功才敢访问 this，防析构后 UAF
    std::weak_ptr<std::atomic<bool>> AliveToken() const { return alive_; }

    std::function<void(const cJSON* root)>                          on_incoming_json_;
    std::function<void(std::unique_ptr<AudioStreamPacket> packet)>  on_incoming_audio_;
    std::function<void()>                                           on_audio_channel_opened_;
    std::function<void()>                                           on_audio_channel_closed_;
    std::function<void(const std::string& message)>                 on_network_error_;
    std::function<void()>                                           on_connected_;
    std::function<void()>                                           on_disconnected_;

    int server_sample_rate_ = 24000;    // 采样率，单位 Hz
    int server_frame_duration_ = 60;    // 每帧时长，单位 ms
    bool error_occurred_ = false;       // 通道是否发生过错误（影响 IsAudioChannelOpened）
    std::string session_id_;            // 当前会话 ID
    std::chrono::time_point<std::chrono::steady_clock> last_incoming_time_;  // 最近收包时间，用于判超时

    virtual bool SendText(const std::string& text) = 0;  ///< 各协议把 JSON 文本发往服务器的入口
    virtual void SetError(const std::string& message);
    void SetError(const std::string& message, const std::string& detail);
    bool IsTimeout() const;  

private:

    /// @brief “操作”事件结构
    struct PendingOp {
        OpKind kind{OpKind::kStart};    // 操作类型
        OpDone done;                    // 完成回调
    };

    // ops_ 是唯一允许非 bg 线程访问的状态，用 mutex 保护
    mutable std::mutex                      ops_mutex_;         // 操作事件锁
    std::map<OperationHandle, PendingOp>    ops_;               // 句柄到操作事件的映射
    OperationHandle                         next_handle_{1};    // 下一分配句柄

    // 持有 weak_ptr 的回调在对象析构后 lock() 失败，从而跳过对 this 的访问。
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);  // 存活令牌
};

#endif  // PROTOCOL_H
