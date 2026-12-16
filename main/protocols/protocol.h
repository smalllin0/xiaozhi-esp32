#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <cJSON.h>
#include <chrono>
#include <functional>
#include <string>
#include <vector>

struct AudioStreamPacket {
    int sample_rate = 0;
    int frame_duration = 0;
    uint32_t timestamp = 0;
    uint32_t playback_id = 0;
    uint32_t media_position_ms = 0;
    std::vector<uint8_t> payload;
};

struct BinaryProtocol2 {
    uint16_t version;
    uint16_t type;          // Message type (0: OPUS, 1: JSON)
    uint32_t reserved;      // Reserved for future use
    uint32_t timestamp;     // Timestamp in milliseconds (used for server-side AEC)
    uint32_t payload_size;  // Payload size in bytes
    uint8_t payload[];      // Payload data
} __attribute__((packed));

struct BinaryProtocol3 {
    uint8_t type;
    uint8_t reserved;
    uint16_t payload_size;
    uint8_t payload[];
} __attribute__((packed));

enum AbortReason { kAbortReasonNone, kAbortReasonWakeWordDetected };

enum ListeningMode {
    kListeningModeAutoStop,
    kListeningModeManualStop,
    kListeningModeRealtime      // 需要 AEC 支持
};

/// @brief 通信协议层抽象
/// @note 行为契约抽象
class Protocol {
public:
    virtual ~Protocol() = default;

    /// @brief 添加客户端能力
    /// @note hared device capability source for transport hello and OTA protocol.features.
    static void AddClientCapabilities(cJSON* root, bool include_text_font = true);

    /// @brief 获取服务器采样率
    inline int server_sample_rate() const { return server_sample_rate_; }
    /// @brief 获取服务器帧时长
    inline int server_frame_duration() const { return server_frame_duration_; }
    /// @brief 获取会话ID
    inline const std::string& session_id() const { return session_id_; }

    /// @brief 设置音频数据到达回调
    void OnIncomingAudio(std::function<void(std::unique_ptr<AudioStreamPacket> packet)> callback);
    /// @brief 设置JSON数据到达回调
    void OnIncomingJson(std::function<void(const cJSON* root)> callback);
    /// @brief 设置音频通道打开回调
    void OnAudioChannelOpened(std::function<void()> callback);
    /// @brief 设置音频通道关闭回调
    void OnAudioChannelClosed(std::function<void()> callback);
    /// @brief 设置网络错误回调
    void OnNetworkError(std::function<void(const std::string& message)> callback);
    /// @brief 设置连接成功回调
    void OnConnected(std::function<void()> callback);
    /// @brief 设置连接断开回调
    void OnDisconnected(std::function<void()> callback);

    /// @brief 初始化协议（建MQTT连接、WS推迟到开通道）
    virtual bool Start() = 0;

    /// @brief 建立双向音频通道（含hello握手）
    virtual bool OpenAudioChannel() = 0;

    /// @brief 关闭双向音频通道（可选发goodbye）
    virtual void CloseAudioChannel(bool send_goodbye = true) = 0;

    /// @brief 查询通道是否活跃
    virtual bool IsAudioChannelOpened() const = 0;
    /// @brief 发一帧Opus音频
    virtual bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) = 0;
    // Called in the existing application/network-send context, never a timer callback.
    virtual void ProcessPending() {}
    /// @brief 发送唤醒词检测事件
    virtual void SendWakeWordDetected(const std::string& wake_word);
    /// @brief 发送开始监听事件
    virtual void SendStartListening(ListeningMode mode);
    /// @brief 发送停止监听事件
    virtual void SendStopListening();
    /// @brief 发送打断说话事件
    virtual void SendAbortSpeaking(AbortReason reason);
    /// @brief 发送MCP消息
    virtual void SendMcpMessage(const std::string& message);

protected:
    std::function<void(const cJSON* root)> on_incoming_json_;
    std::function<void(std::unique_ptr<AudioStreamPacket> packet)> on_incoming_audio_;
    std::function<void()> on_audio_channel_opened_;
    std::function<void()> on_audio_channel_closed_;
    std::function<void(const std::string& message)> on_network_error_;
    std::function<void()> on_connected_;
    std::function<void()> on_disconnected_;

    int server_sample_rate_ = 24000;    // 采样率，单位Hz
    int server_frame_duration_ = 60;    // 帧长，单位ms
    bool error_occurred_ = false;       // 是否发生错误
    std::string session_id_;            // 当前会话ID
    std::chrono::time_point<std::chrono::steady_clock> last_incoming_time_; // 最后一次收到消息的时间

    virtual bool SendText(const std::string& text) = 0;
    virtual void SetError(const std::string& message);
    void SetError(const std::string& message, const std::string& detail);
    virtual bool IsTimeout() const;
};

#endif  // PROTOCOL_H
