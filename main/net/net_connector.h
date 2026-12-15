#ifndef NETX_NET_CONNECTOR_H
#define NETX_NET_CONNECTOR_H

#include <cstdint>
#include <memory>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "my_tls.h"  // AsyncTlsClient / AsyncClient / net::ITransport

/// @brief 一次"建链"（TCP 或 TLS）的同步封装
///
/// 【为什么需要它】
///   my-asynctcp 的 AsyncClient / my-tls 的 AsyncTlsClient 都是异步的：
///   Connect() 只发起，字节流通过 OnReady 在后台线程交出来。而本工程的
///   调用点（OTA、通知音频、协议建链）都是同步语义，所以这里把
///   "发起 + 等结果" 收成一个 Open()，上层拿到的一定是可收发的 ITransport。
///
/// 【线程模型】
///   - Open() 可在任意线程调用，但**不能在 MyBackground 后台线程上调用**：
///     OnReady 在后台线程执行，在后台线程里等自己会直接卡死。
///   - 交付之后 transport() 归调用方使用（收发回调也在后台线程）。
class NetConnector {
public:
    NetConnector() = default;
    ~NetConnector();

    NetConnector(const NetConnector&) = delete;
    NetConnector& operator=(const NetConnector&) = delete;

    /// @brief 建链并等待字节流可用
    /// @param tls true 走 my-tls（SNI / 证书名用 host）
    /// @return false = DNS / SYN / 握手失败或超时，原因看 LastError()
    bool Open(const std::string& host, uint16_t port, bool tls, int timeout_ms);

    net::ITransport* transport() const { return transport_; }
    const std::string& LastError() const { return error_; }

    /// @brief 关闭并回收（同步；可重复调用）
    void Close();

private:
    static void ReadyThunk(void* ctx, net::ITransport* transport);
    static void FailThunk(void* ctx, err_t err);

    // 析构顺序：done_ 最后销毁（transport / client 先收尾）
    SemaphoreHandle_t done_{nullptr};
    std::unique_ptr<AsyncTlsClient> tls_;
    std::unique_ptr<AsyncClient> plain_;
    net::ITransport* transport_{nullptr};
    err_t fail_code_{0};
    bool failed_{false};
    std::string error_;
};

#endif  // NETX_NET_CONNECTOR_H
