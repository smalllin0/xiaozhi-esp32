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
#include <functional>
#include <memory>
#include <string>

#include "net/network_error.h"

/// @brief HTTP/1.1 客户端（同步语义，流式读写）
class Http {
public:
    virtual ~Http() = default;

    virtual void SetTimeout(int timeout_ms) = 0;
    virtual void SetHeader(const std::string& key, const std::string& value) = 0;
    virtual void SetContent(std::string&& content) = 0;
    virtual void SetKeepAlive(bool enable) = 0;
    virtual NetworkResult<> Open(const std::string& method, const std::string& url) = 0;
    virtual void Close() = 0;
    virtual NetworkResult<int> Read(char* buffer, size_t buffer_size) = 0;
    virtual NetworkResult<int> Write(const char* buffer, size_t buffer_size) = 0;
    virtual NetworkResult<int> GetStatusCode() = 0;
    virtual std::string GetResponseHeader(const std::string& key) const = 0;
    virtual size_t GetBodyLength() = 0;
    virtual std::string ReadAll() = 0;
};

/// @brief WebSocket 客户端
class WebSocket {
public:
    virtual ~WebSocket() = default;

    virtual void SetHeader(const char* key, const char* value) = 0;
    virtual void SetReceiveBufferSize(size_t size) = 0;
    virtual bool IsConnected() const = 0;
    virtual NetworkResult<> Connect(const char* uri) = 0;

    virtual bool Send(const std::string& data) = 0;
    virtual bool Send(const void* data, size_t len, bool binary = false, bool fin = true) = 0;
    virtual void Ping() = 0;
    virtual bool SendPong(const void* data, size_t len) = 0;
    virtual void Close() = 0;

    virtual void OnConnected(std::function<void()> callback) = 0;
    virtual void OnDisconnected(std::function<void()> callback) = 0;
    virtual void OnData(std::function<void(const char*, size_t, bool binary)> callback) = 0;
    virtual void OnError(std::function<void(const NetworkError&)> callback) = 0;
    virtual void OnPing(std::function<void(const char*, size_t)> callback) = 0;
    virtual void OnPong(std::function<void(const char*, size_t)> callback) = 0;
};

/// @brief UDP 会话（音频通道用）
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

/// @brief MQTT 3.1.1 客户端
class Mqtt {
public:
    virtual ~Mqtt() = default;

    void SetKeepAlive(int keep_alive_seconds) { keep_alive_seconds_ = keep_alive_seconds; }

    virtual NetworkResult<> Connect(const std::string broker_address, int broker_port,
                                    const std::string client_id, const std::string username,
                                    const std::string password) = 0;
    virtual void Disconnect() = 0;
    virtual bool Publish(const std::string topic, const std::string payload, int qos = 0) = 0;
    virtual bool Subscribe(const std::string topic, int qos = 0) = 0;
    virtual bool Unsubscribe(const std::string topic) = 0;
    virtual bool IsConnected() = 0;

    virtual void OnConnected(std::function<void()> callback) = 0;
    virtual void OnDisconnected(std::function<void()> callback) = 0;
    virtual void OnMessage(
        std::function<void(const std::string& topic, const std::string& payload)> callback) = 0;
    virtual void OnError(std::function<void(const std::string& error)> callback) = 0;

protected:
    int keep_alive_seconds_ = 120;
};

/// @brief 板级网络工厂
class NetworkInterface {
public:
    virtual ~NetworkInterface() = default;

    virtual std::unique_ptr<Http> CreateHttp(int connect_id = -1) = 0;
    virtual std::unique_ptr<Udp> CreateUdp(int connect_id = -1) = 0;
    virtual std::unique_ptr<Mqtt> CreateMqtt(int connect_id = -1) = 0;
    virtual std::unique_ptr<WebSocket> CreateWebSocket(int connect_id = -1) = 0;
};

#endif  // NETX_NETWORK_INTERFACE_H
