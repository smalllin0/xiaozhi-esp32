#ifndef NETX_NETWORK_INTERFACE_H
#define NETX_NETWORK_INTERFACE_H

// 网络层抽象：板级只暴露"能造出什么连接"，协议层只依赖这些接口。
//
// 实现全部落在 smallin 自建组件上：
//   HTTP       -> my-asynctcp + my-tls(+my-asyncwebserver 的 HttpParser)
//   WebSocket  -> my-asyncwebserver 的 aw::WsClient
//   MQTT       -> my-mqtt 的 my::MqttClient
//   UDP        -> my-asyncudp 的 AsyncUdp
//   WiFi       -> my-wifi
// 原先的 78/esp-ml307（AT 模组 HTTP/MQTT/UDP/WebSocket）与
// 78/esp-wifi-connect 已不再参与构建。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "net/network_error.h"

/// @brief HTTP 请求头
struct HttpHeader {
    std::string name;
    std::string value;
};

/// @brief 单次 HTTP 请求描述
/// @note 对应 aw::HttpClientRequest；本结构不依赖组件类型，隔离 net 抽象层。
struct HttpRequest {
    std::string method{"GET"};
    std::string url;
    std::vector<HttpHeader> headers;
    std::string body;                       ///< 固定 body；chunked 上传留待后续
    int timeout_ms{10000};
    uint64_t max_body_bytes{16ull * 1024 * 1024};  ///< 响应体上限，超限以 ReceiveFailed 报错
};

/// @brief 响应头快照（body 不在此处，始终走事件流式交付）
struct HttpHead {
    int status_code{0};
    std::string reason;
    std::vector<HttpHeader> headers;
    uint64_t content_length{0};

    const std::string* FindHeader(const std::string& name) const;
    std::string GetHeader(const std::string& name) const;
};

/// @brief HTTP 响应事件（回调全部在 MyBackground 线程执行）
/// @note 组件层不聚合 body：on_body 逐块交付，是否缓存由使用方决定。
struct HttpEvents {
    std::function<void(const HttpHead&)>                on_head;
    std::function<void(const char* data, size_t len)>   on_body;
    std::function<void()>                               on_done;
    std::function<void(const NetworkError& error)>      on_error;
};

/// @brief HTTP/1.1 客户端（异步事件式）
///
/// 【线程模型】Start/Cancel/Close 均可直接在 MyBackground 线程调用，不阻塞。
/// 所有事件回调（on_head/on_body/on_done/on_error）都在 MyBackground 线程执行。
/// 使用方如需在普通 task 里等待结果，自行用信号量/条件变量收口——不要在 bg 上等。
class Http {
public:
    virtual ~Http() = default;

    /// @brief 发起请求，立即返回；结果通过事件回调交付
    virtual void Start(const HttpRequest& request, HttpEvents events) = 0;
    /// @brief 取消当前请求；在 bg 上产生 on_error(ServerDisconnected)
    virtual void Cancel() = 0;
    /// @brief 关闭连接并回收
    virtual void Close() = 0;
};

/// @brief WebSocket 连接事件（回调全部在 MyBackground 线程执行）
/// @note 与 HttpEvents 一致：随 ConnectAsync 一次性传入，无需逐个 setter。
struct WebSocketEvents {
    std::function<void()>                                           on_connected;
    std::function<void()>                                           on_disconnected;
    std::function<void(const char* data, size_t len, bool binary)>  on_data;
    std::function<void(const NetworkError& error)>                  on_error;
    std::function<void(const char* data, size_t len)>               on_ping;
    std::function<void(const char* data, size_t len)>               on_pong;
};

/// @brief WebSocket 客户端
/// @note 推模式（on_data），事件随 ConnectAsync 一次性传入
class WebSocket {
public:
    using ConnectDone = std::function<void(const NetworkError& error)>;

    virtual ~WebSocket() = default;

    virtual void SetHeader(const char* key, const char* value) = 0;
    virtual void SetReceiveBufferSize(size_t size) = 0;
    virtual bool IsConnected() const = 0;
    /// @brief 发起连接，立即返回；持续事件由 events 交付，连接结果由 done 一次性收口
    virtual void ConnectAsync(const char* uri, WebSocketEvents events, ConnectDone done) = 0;

    virtual bool Send(const std::string& data) = 0;
    virtual bool Send(const void* data, size_t len, bool binary = false, bool fin = true) = 0;
    virtual void Ping() = 0;
    virtual bool SendPong(const void* data, size_t len) = 0;
    virtual void Close() = 0;
};

/// @brief UDP 会话（音频通道用）
/// @note 推模式 + 会话？？
class Udp {
public:
    virtual ~Udp() = default;

    virtual NetworkResult<> Connect(const std::string& host, int port) = 0;
    virtual void Disconnect() = 0;
    virtual int Send(const std::string& data) = 0;
    virtual void OnMessage(std::function<void(const std::string& data)> callback) = 0;

    bool connected() const { return connected_.load(std::memory_order_acquire); }

protected:
    std::atomic<bool> connected_{false};
};

/// @brief MQTT 连接事件（回调全部在 MyBackground 线程执行）
/// @note 与 HttpEvents 一致：随 ConnectAsync 一次性传入，无需逐个 setter。
struct MqttEvents {
    std::function<void()>                                                       on_connected;
    std::function<void()>                                                       on_disconnected;
    std::function<void(const std::string& topic, const std::string& payload)>   on_message;
    std::function<void(const std::string& error)>                               on_error;
};

/// @brief MQTT 3.1.1 客户端
/// @note 推模式（on_message）+ 可选 keepalive；事件随 ConnectAsync 一次性传入
class Mqtt {
public:
    using ConnectDone = std::function<void(const NetworkError& error)>;

    virtual ~Mqtt() = default;

    void SetKeepAlive(int keep_alive_seconds) { keep_alive_seconds_ = keep_alive_seconds; }

    virtual void ConnectAsync(const std::string broker_address, int broker_port,
                              const std::string client_id, const std::string username,
                              const std::string password, MqttEvents events, ConnectDone done) = 0;
    virtual void Disconnect() = 0;
    virtual bool Publish(const std::string topic, const std::string payload, int qos = 0) = 0;
    virtual bool Subscribe(const std::string topic, int qos = 0) = 0;
    virtual bool Unsubscribe(const std::string topic) = 0;
    virtual bool IsConnected() = 0;

protected:
    int keep_alive_seconds_ = 120;
};

/// @brief 板级网络工厂
class NetworkInterface {
public:
    virtual ~NetworkInterface() = default;

    virtual std::unique_ptr<Http> CreateHttp(int connect_id = -1) = 0;
    virtual std::unique_ptr<Udp> CreateUdp(int connect_id = -1) = 0;
    virtual std::shared_ptr<Mqtt> CreateMqtt(int connect_id = -1) = 0;
    virtual std::unique_ptr<WebSocket> CreateWebSocket(int connect_id = -1) = 0;
};

#endif  // NETX_NETWORK_INTERFACE_H
