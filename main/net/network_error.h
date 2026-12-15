#ifndef NETX_NETWORK_ERROR_H
#define NETX_NETWORK_ERROR_H

// 网络层统一的错误类型。
//
// 形状刻意与原先 AT 模组组件（78/esp-ml307）的 NetworkResult 保持一致：
//   auto r = http->Open(...);
//   if (!r) { ESP_LOGE(TAG, "%s", r.error().ToString().c_str()); }
// 这样 ota.cc / mcp_tools.cc / notify_player.cc 的调用点不用改写，
// 只是底层从"AT 命令"换成了 my-asynctcp / my-tls / my-asyncwebserver。

#include <expected>
#include <string>

enum class NetworkErrc {
    InvalidArgument,
    NotInitialized,
    Timeout,
    DnsFailed,
    ConnectFailed,
    TlsFailed,
    ProtocolError,
    ServerDisconnected,
    NetworkUnavailable,
    TransmitFailed,
    ReceiveFailed,
    HttpFailed,
    Unknown,
};

class NetworkError {
public:
    NetworkErrc code = NetworkErrc::Unknown;
    int native = 0;

    constexpr NetworkError() = default;
    constexpr NetworkError(NetworkErrc c, int n = 0) : code(c), native(n) {}

    static NetworkError InvalidArgument(int n = 0) { return {NetworkErrc::InvalidArgument, n}; }
    static NetworkError NotInitialized(int n = 0) { return {NetworkErrc::NotInitialized, n}; }
    static NetworkError Timeout(int n = 0) { return {NetworkErrc::Timeout, n}; }
    static NetworkError DnsFailed(int n = 0) { return {NetworkErrc::DnsFailed, n}; }
    static NetworkError ConnectFailed(int n = 0) { return {NetworkErrc::ConnectFailed, n}; }
    static NetworkError TlsFailed(int n = 0) { return {NetworkErrc::TlsFailed, n}; }
    static NetworkError ProtocolError(int n = 0) { return {NetworkErrc::ProtocolError, n}; }
    static NetworkError ServerDisconnected(int n = 0) {
        return {NetworkErrc::ServerDisconnected, n};
    }
    static NetworkError NetworkUnavailable(int n = 0) {
        return {NetworkErrc::NetworkUnavailable, n};
    }
    static NetworkError TransmitFailed(int n = 0) { return {NetworkErrc::TransmitFailed, n}; }
    static NetworkError ReceiveFailed(int n = 0) { return {NetworkErrc::ReceiveFailed, n}; }
    static NetworkError HttpFailed(int n = 0) { return {NetworkErrc::HttpFailed, n}; }
    static NetworkError Unknown(int n = 0) { return {NetworkErrc::Unknown, n}; }

    const char* Name() const;
    const char* Message() const;
    std::string ToString() const;
};

inline bool operator==(const NetworkError& a, const NetworkError& b) {
    return a.code == b.code && a.native == b.native;
}

inline bool operator!=(const NetworkError& a, const NetworkError& b) { return !(a == b); }

template <typename T = void>
using NetworkResult = std::expected<T, NetworkError>;

#endif  // NETX_NETWORK_ERROR_H
