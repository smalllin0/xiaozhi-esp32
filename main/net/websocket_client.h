#ifndef NETX_WEBSOCKET_CLIENT_H
#define NETX_WEBSOCKET_CLIENT_H

#include <memory>

#include "net/network_interface.h"

/// @brief 基于 my-asyncwebserver（aw::WsClient）+ my-asynctcp/my-tls 的 WebSocket 客户端
///
/// 【线程模型】
///   aw::WsClient 自己不带锁，收发都必须落在同一条线程上。这里把它整块
///   放到 MyBackground 后台线程（和 my-asynctcp 的连接回调同一条）：
///   - Connect() 从调用线程发起，等握手结果；
///   - Send()/Ping()/Close() 如果不在后台线程，就投递过去执行，
///     避免和接收侧的 Pump 抢同一个队列。
class WebSocketClient : public WebSocket {
public:
    WebSocketClient();
    ~WebSocketClient() override;

    // 实现细节，公开只是为了让 .cc 里的后台任务函数能取到它
    struct Impl;

    WebSocketClient(const WebSocketClient&) = delete;
    WebSocketClient& operator=(const WebSocketClient&) = delete;

    void SetHeader(const char* key, const char* value) override;
    void SetReceiveBufferSize(size_t size) override;
    bool IsConnected() const override;
    NetworkResult<> Connect(const char* uri) override;

    bool Send(const std::string& data) override;
    bool Send(const void* data, size_t len, bool binary = false, bool fin = true) override;
    void Ping() override;
    bool SendPong(const void* data, size_t len) override;
    void Close() override;

    void OnConnected(std::function<void()> callback) override;
    void OnDisconnected(std::function<void()> callback) override;
    void OnData(std::function<void(const char*, size_t, bool binary)> callback) override;
    void OnError(std::function<void(const NetworkError&)> callback) override;
    void OnPing(std::function<void(const char*, size_t)> callback) override;
    void OnPong(std::function<void(const char*, size_t)> callback) override;

private:
    std::shared_ptr<Impl> impl_;
};

#endif  // NETX_WEBSOCKET_CLIENT_H
