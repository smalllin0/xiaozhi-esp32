#ifndef NETX_NET_UTIL_H
#define NETX_NET_UTIL_H

#include <cstdint>
#include <string>

#include "lwip/ip_addr.h"

/// @brief 一次 URL 拆解的结果
/// @note 只支持 http / https / ws / wss；不支持 IPv6 字面量与 userinfo，
///       设备连的都是普通域名（与原先 AT 模组版本的支持范围一致）。
struct NetUrl {
    bool        tls{false};
    std::string host;         ///< 主机名，不含端口
    uint16_t    port{80};
    std::string path;         ///< 以 '/' 开头，含 query
    std::string host_header;  ///< Host 头：默认端口时不带端口
};

/// @brief 解析 URL
/// @param websocket true 时接受 ws / wss
/// @return false = 语法不认识（缺 scheme、空主机、端口非法等）
bool ParseNetUrl(const std::string& url, bool websocket, NetUrl& out);

/// @brief 域名 → IPv4 字符串
/// @return false = DNS 失败
bool ResolveIPv4(const std::string& host, std::string& ip_text);

/// @brief 域名 → lwIP 地址（数字字面量直接过）
bool ResolveIPv4(const std::string& host, ip_addr_t& out);

/// @brief 进程级 TLS 客户端控制面初始化（幂等）
/// @note 用 IDF 内置根证书包（CONFIG_MBEDTLS_CERTIFICATE_BUNDLE），
///       所以每个域名都不用单独配 CA；hostname 由每条连接自己带，
///       api.tenclass.net / broker / api.tavily.com 可以并存。
bool InitTlsClient();

#endif  // NETX_NET_UTIL_H
