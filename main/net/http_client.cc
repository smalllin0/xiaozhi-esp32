#include "net/http_client.h"

#include <esp_log.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
    const char* TAG = "NetHttp";

    std::string ToUpper(std::string value)
    {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        });
        return value;
    }

    std::string ToLower(std::string value)
    {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return value;
    }

    struct UrlKeyParts {
        std::string scheme;
        std::string host;
        uint16_t port{0};
    };

    uint16_t ParsePort(const std::string& text, uint16_t fallback)
    {
        if (text.empty()) {
            return fallback;
        }
        char* end = nullptr;
        const unsigned long value = std::strtoul(text.c_str(), &end, 10);
        if (end == text.c_str() || *end != '\0' || value > 65535) {
            return fallback;
        }
        return static_cast<uint16_t>(value);
    }

    /// @brief 只取 scheme/host/port 作池键；路径/查询串不同不影响连接复用。
    UrlKeyParts ParseUrlKey(const std::string& url)
    {
        UrlKeyParts parts;
        size_t host_begin = 0;
        const auto scheme_end = url.find("://");
        if (scheme_end == std::string::npos) {
            parts.scheme = "http";
        } else {
            parts.scheme = ToLower(url.substr(0, scheme_end));
            host_begin = scheme_end + 3;
        }

        const auto host_end = url.find_first_of("/?#", host_begin);
        std::string authority = url.substr(host_begin, host_end == std::string::npos
                                                          ? std::string::npos
                                                          : host_end - host_begin);
        const auto at = authority.find('@');
        if (at != std::string::npos) {
            authority.erase(0, at + 1);
        }

        parts.port = parts.scheme == "https" ? 443 : 80;
        if (!authority.empty() && authority.front() == '[') {
            const auto close = authority.find(']');
            if (close != std::string::npos) {
                parts.host = authority.substr(1, close - 1);
                if (close + 1 < authority.size() && authority[close + 1] == ':') {
                    parts.port = ParsePort(authority.substr(close + 2), parts.port);
                }
            } else {
                parts.host = authority;
            }
        } else {
            const auto colon = authority.rfind(':');
            if (colon != std::string::npos) {
                parts.port = ParsePort(authority.substr(colon + 1), parts.port);
                authority.resize(colon);
            }
            parts.host = std::move(authority);
        }
        parts.host = ToLower(std::move(parts.host));
        return parts;
    }

    std::string MakePoolKey(const std::string& url, const aw::HttpClientConfig& config)
    {
        const auto parts = ParseUrlKey(url);
        return parts.scheme + "://" + parts.host + ":" + std::to_string(parts.port) +
               "|to=" + std::to_string(config.timeout_ms) +
               "|max=" + std::to_string(config.max_body_bytes) +
               "|buf=" + std::to_string(config.max_buffered_bytes) +
               "|ka=" + (config.keep_alive ? "1" : "0") +
               "|idle=" + std::to_string(config.keep_alive_idle_ms);
    }

    struct HttpClientPool {
        std::mutex mutex;
        std::unordered_map<std::string, std::vector<std::shared_ptr<aw::AsyncHttpClient>>> clients;
    };

    HttpClientPool& GetHttpClientPool()
    {
        static HttpClientPool pool;
        return pool;
    }
}  // namespace

namespace netx {

std::shared_ptr<aw::AsyncHttpClient> AcquireHttpClient(const std::string& url,
                                                       const aw::HttpClientConfig& config)
{
    const auto key = MakePoolKey(url, config);
    auto& pool = GetHttpClientPool();
    std::lock_guard<std::mutex> lock(pool.mutex);
    auto& bucket = pool.clients[key];
    // use_count()==1 表示只有池持有它，即空闲可复用；否则并发请求各用一个 client，
    // 避免一个 wrapper 的 Cancel() 取消到另一个 wrapper 的请求。
    for (const auto& client : bucket) {
        if (client.use_count() == 1) {
            return client;
        }
    }
    auto client = std::make_shared<aw::AsyncHttpClient>(config);
    bucket.push_back(client);
    return client;
}

}  // namespace netx

/// @brief 查找指定头
const std::string* HttpHead::FindHeader(const std::string& name) const 
{
    for (const auto& h : headers) {
        if (ToUpper(h.name) == ToUpper(name)) {
            return &h.value;
        }
    }
    return nullptr;
}

/// @brief 获取指定头的值
std::string HttpHead::GetHeader(const std::string& name) const 
{
    const auto* value = FindHeader(name);
    return value != nullptr ? *value : std::string();
}

/// @brief 将组件的错误映射为工程的错误信息
NetworkError HttpClient::MapError(aw::HttpClientError error) 
{
    switch (error) {
        case aw::HttpClientError::kInvalidArgument:
        case aw::HttpClientError::kInvalidUrl:
        case aw::HttpClientError::kBadRequest:
            return NetworkError::InvalidArgument();
        case aw::HttpClientError::kDnsFailed:
            return NetworkError::DnsFailed();
        case aw::HttpClientError::kConnectFailed:
            return NetworkError::ConnectFailed();
        case aw::HttpClientError::kTlsInitFailed:
            return NetworkError::TlsFailed();
        case aw::HttpClientError::kTimeout:
            return NetworkError::Timeout();
        case aw::HttpClientError::kSendFailed:
            return NetworkError::TransmitFailed();
        case aw::HttpClientError::kParseError:
            return NetworkError::ProtocolError();
        case aw::HttpClientError::kPeerClosed:
            return NetworkError::ServerDisconnected();
        case aw::HttpClientError::kBodyOverflow:
            return NetworkError::ReceiveFailed();
        case aw::HttpClientError::kAborted:
            return NetworkError::ServerDisconnected();
        case aw::HttpClientError::kNone:
        case aw::HttpClientError::kUnknown:
        default:
            return NetworkError::Unknown();
    }
}

HttpClient::HttpClient() : state_(std::make_shared<HttpState>()) {}

HttpClient::~HttpClient() { Close(); }

/// @brief HttpReq请求转译为aw的，将组件事件转译为HttpEvents
void HttpClient::Start(const HttpRequest& request, HttpEvents events)
{
    aw::HttpClientConfig config;
    config.timeout_ms = request.timeout_ms;
    config.max_body_bytes = request.max_body_bytes;
    config.keep_alive = true;
    config.keep_alive_idle_ms = netx::kHttpKeepAliveIdleMs;

    // client 由共享池持有，配置相同的请求复用同一条 TCP/TLS 连接；
    // 每个桶配置固定，不会因并发请求互相改写 timeout/max_body。
    client_ = netx::AcquireHttpClient(request.url, config);
    state_->active.store(true, std::memory_order_release);

    aw::HttpClientRequest aw_request;
    aw_request.method = request.method;
    aw_request.url = request.url;
    aw_request.body = request.body;
    aw_request.body_mode = request.body.empty() ? aw::HttpClientBodyMode::kNone
                                                : aw::HttpClientBodyMode::kFixed;
    for (const auto& h : request.headers) {
        aw_request.headers.push_back(aw::Header{h.name, h.value});
    }

    // 用 shared_ptr 持有 events：Start 成功时回调持有它，同步失败时本函数仍可通知。
    auto shared_events = std::make_shared<HttpEvents>(std::move(events));
    auto state = state_;
    aw::AsyncHttpClient::Callback callback = [shared_events, state](const aw::AsyncHttpClientEvent& ev) {
        auto& events = *shared_events;
        if (ev.type == aw::AsyncHttpClientEvent::Type::kDone ||
            ev.type == aw::AsyncHttpClientEvent::Type::kError) {
            state->active.store(false, std::memory_order_release);
        }
        switch (ev.type) {
            case aw::AsyncHttpClientEvent::Type::kHead: {
                HttpHead head;
                head.status_code = ev.head.status_code;
                head.reason = ev.head.reason;
                head.content_length = ev.head.content_length;
                for (const auto& h : ev.head.headers) {
                    head.headers.push_back(HttpHeader{h.name, h.value});
                }
                if (events.on_head) {
                    events.on_head(head);
                }
                break;
            }
            case aw::AsyncHttpClientEvent::Type::kBody:
                if (events.on_body && ev.len != 0) {
                    events.on_body(reinterpret_cast<const char*>(ev.data), ev.len);
                }
                break;
            case aw::AsyncHttpClientEvent::Type::kDone:
                if (events.on_done) {
                    events.on_done();
                }
                break;
            case aw::AsyncHttpClientEvent::Type::kError:
                if (events.on_error) {
                    events.on_error(MapError(ev.error));
                }
                break;
        }
    };

    if (!client_->Start(aw_request, std::move(callback))) {
        state_->active.store(false, std::memory_order_release);
        const auto error = client_->LastError();
        ESP_LOGE(TAG, "Start failed: %s (%s)", aw::HttpClientErrorToString(error),
                 client_->LastErrorMessage().c_str());
        if (shared_events->on_error) {
            shared_events->on_error(MapError(error));
        }
    }
}

void HttpClient::Cancel()
{
    // 只在请求仍在途时取消：HttpAwait 超时后调用 Close() 靠这里中止回调，
    // 正常完成后 Close() 不碰池内连接，让 keep-alive 连接留给下一条请求。
    if (client_ != nullptr &&
        state_->active.exchange(false, std::memory_order_acq_rel)) {
        client_->Cancel();
    }
}

void HttpClient::Close() { Cancel(); }
