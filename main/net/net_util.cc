#include "net/net_util.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>

#include <esp_log.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>

#include "my_tls.h"

namespace {
const char* TAG = "NetUtil";
std::atomic<bool> tls_ready{false};
}  // namespace

bool ParseNetUrl(const std::string& url, bool websocket, NetUrl& out) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos || scheme_end == 0) {
        return false;
    }

    std::string scheme;
    scheme.reserve(scheme_end);
    for (size_t i = 0; i < scheme_end; ++i) {
        scheme.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(url[i]))));
    }

    uint16_t default_port = 0;
    if (scheme == "http") {
        default_port = 80;
    } else if (scheme == "https") {
        default_port = 443;
        out.tls = true;
    } else if (websocket && scheme == "ws") {
        default_port = 80;
    } else if (websocket && scheme == "wss") {
        default_port = 443;
        out.tls = true;
    } else {
        return false;
    }
    out.port = default_port;
    out.tls = (scheme == "https" || scheme == "wss");

    const size_t host_begin = scheme_end + 3;
    if (host_begin >= url.size()) {
        return false;
    }

    const size_t path_begin = url.find('/', host_begin);
    const size_t authority_end = (path_begin == std::string::npos) ? url.size() : path_begin;
    std::string authority = url.substr(host_begin, authority_end - host_begin);
    if (authority.empty()) {
        return false;
    }

    // 去掉可能的 userinfo（虽然当前不主动支持，但别把它当主机名）
    if (const auto at = authority.rfind('@'); at != std::string::npos) {
        authority.erase(0, at + 1);
    }

    out.host.clear();
    out.host_header.clear();
    bool explicit_port = false;
    if (const auto colon = authority.rfind(':'); colon != std::string::npos) {
        out.host = authority.substr(0, colon);
        const std::string port_text = authority.substr(colon + 1);
        if (port_text.empty()) {
            return false;
        }
        unsigned long parsed = 0;
        for (char c : port_text) {
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                return false;
            }
            parsed = parsed * 10 + static_cast<unsigned long>(c - '0');
            if (parsed > 65535) {
                return false;
            }
        }
        if (parsed == 0) {
            return false;
        }
        out.port = static_cast<uint16_t>(parsed);
        explicit_port = true;
    } else {
        out.host = authority;
    }
    if (out.host.empty()) {
        return false;
    }

    out.host_header = out.host;
    if (explicit_port) {
        out.host_header += ":";
        out.host_header += std::to_string(out.port);
    }

    out.path = (path_begin == std::string::npos) ? "/" : url.substr(path_begin);
    if (out.path.empty()) {
        out.path = "/";
    }
    return true;
}

bool ResolveIPv4(const std::string& host, ip_addr_t& out) {
    if (host.empty()) {
        return false;
    }

    ip_addr_t literal{};
    if (ipaddr_aton(host.c_str(), &literal) != 0) {
        out = literal;
        out.type = IPADDR_TYPE_V4;
        return true;
    }

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* result = nullptr;
    const int rc = lwip_getaddrinfo(host.c_str(), nullptr, &hints, &result);
    if (rc != 0 || result == nullptr) {
        ESP_LOGW(TAG, "DNS lookup failed for %s (rc=%d)", host.c_str(), rc);
        return false;
    }

    bool ok = false;
    for (auto* item = result; item != nullptr; item = item->ai_next) {
        if (item->ai_family != AF_INET || item->ai_addr == nullptr) {
            continue;
        }
        const auto* addr = reinterpret_cast<const struct sockaddr_in*>(item->ai_addr);
        out.type = IPADDR_TYPE_V4;
        out.u_addr.ip4.addr = addr->sin_addr.s_addr;
        ok = true;
        break;
    }
    lwip_freeaddrinfo(result);
    if (!ok) {
        ESP_LOGW(TAG, "No IPv4 address for %s", host.c_str());
    }
    return ok;
}

bool ResolveIPv4(const std::string& host, std::string& ip_text) {
    ip_addr_t addr{};
    if (!ResolveIPv4(host, addr)) {
        return false;
    }
    char text[24] = {};
    if (ipaddr_ntoa_r(&addr, text, sizeof(text)) == nullptr) {
        return false;
    }
    ip_text = text;
    return true;
}

bool InitTlsClient() {
    if (tls_ready.load(std::memory_order_acquire)) {
        return true;
    }

    TlsClientConfig config;
    config.use_crt_bundle = true;
    config.verify = true;
    config.require_hostname = true;
    // hostname 留空：默认名由每条连接的 AsyncTlsClient 自己带，
    // 这样同一进程里 OTA / WebSocket / MQTT / Tavily 各用各的域名。
    config.hostname = nullptr;

    if (!TlsClient::GetInstance().Begin(config)) {
        ESP_LOGE(TAG, "TLS client init failed: %s", TlsClient::GetInstance().LastError());
        return false;
    }
    tls_ready.store(true, std::memory_order_release);
    return true;
}
