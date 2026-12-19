#ifndef NETX_NET_CONNECTOR_H
#define NETX_NET_CONNECTOR_H

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <freertos/FreeRTOS.h>

#include "my_tls.h"  // AsyncTlsClient / AsyncClient / net::ITransport
#include "net/network_error.h"

/// @brief 一次"建链"（TCP 或 TLS）的异步封装
///
/// 【为什么需要它】
///   my-asynctcp 的 AsyncClient / my-tls 的 AsyncTlsClient 都是异步的：
///   Connect() 只发起，字节流通过 OnReady 在后台线程交出来。这里把
///   "发起 + 回调交付" 收成一个 OpenAsync()，没有信号量、没有阻塞等待。
///
/// 【线程模型】
///   - OpenAsync() 可在任意线程调用（自身不阻塞）。
///   - 底层保证 OnReady / OnFail 在 MyBackground 后台线程触发，
///     done 因此也在 bg 线程执行，调用方可直接串下一步。
///   - DNS 解析不在这里做（getaddrinfo 阻塞）：调用方先在短 task 里
///     解析好 ip_addr_t 再传进来；hostname 仍要传，用于 TLS SNI / 证书校验。
class NetConnector {
public:
    /// @param transport 建链成功后的字节流；失败为 nullptr
    /// @param error     成功为默认构造的 NetworkError{}，失败带具体错误码
    using OpenDone = std::function<void(net::ITransport* transport, const NetworkError& error)>;

    NetConnector() = default;
    ~NetConnector();

    NetConnector(const NetConnector&) = delete;
    NetConnector& operator=(const NetConnector&) = delete;

    /// @brief 发起建链，结果由 done 在 bg 线程回调
    /// @param hostname 域名（TLS SNI / 证书名校验用；明文连接可传空串）
    /// @param addr     已解析的 IPv4 地址
    /// @param tls      true 走 my-tls
    void OpenAsync(const std::string& hostname, const ip_addr_t& addr, uint16_t port,
                   bool tls, OpenDone done);

    net::ITransport* transport() const { return transport_; }

    /// @brief 关闭并回收（可重复调用）
    void Close();

private:
    static void ReadyThunk(void* ctx, net::ITransport* transport);
    static void FailThunk(void* ctx, err_t err);

    std::unique_ptr<AsyncTlsClient> tls_;
    std::unique_ptr<AsyncClient> plain_;
    net::ITransport* transport_{nullptr};
    OpenDone pending_done_;
};

#endif  // NETX_NET_CONNECTOR_H
