#ifndef NETX_UDP_CLIENT_H
#define NETX_UDP_CLIENT_H

#include <functional>
#include <memory>
#include <string>

#include "AsyncUdp.h"
#include "lwip/ip_addr.h"
#include "net/network_interface.h"

/// @brief 基于 my-asyncudp（AsyncUdp）的 UDP 会话
///
/// MQTT/UDP 音频通道用：本地绑定固定端口，向 server hello 给的地址发密文，
/// 收到的报文原样交给协议层解密（探活包的判断也在协议层）。
/// 收包回调来自 my-asyncudp 自己的后台任务，因此不能在回调里做阻塞操作。
class UdpClient : public Udp {
public:
    UdpClient() = default;
    ~UdpClient() override;

    UdpClient(const UdpClient&) = delete;
    UdpClient& operator=(const UdpClient&) = delete;

    NetworkResult<> Connect(const std::string& host, int port) override;
    void Disconnect() override;
    int Send(const std::string& data) override;
    void OnMessage(std::function<void(const std::string& data)> callback) override;

private:
    static void PacketThunk(void* arg, uint8_t* data, size_t len, const ip_addr_t& from,
                            uint16_t from_port);
    static void ErrorThunk(void* arg, err_t err);

    std::unique_ptr<AsyncUdp> socket_;
    ip_addr_t remote_{};
    uint16_t remote_port_{0};
    std::function<void(const std::string&)> on_message_;
};

#endif  // NETX_UDP_CLIENT_H
