#include "net/http_client.h"

#include <esp_log.h>
#include <algorithm>
#include <cctype>
#include <memory>
#include <utility>

namespace {
    const char* TAG = "NetHttp";

    std::string ToUpper(std::string value) 
    {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        });
        return value;
    }
}  // namespace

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

HttpClient::HttpClient() = default;

HttpClient::~HttpClient() { Close(); }

/// @brief HttpReq请求转译为aw的，将组件事件转译为HttpEvents
void HttpClient::Start(const HttpRequest& request, HttpEvents events) 
{
    aw::HttpClientConfig config;
    config.timeout_ms = request.timeout_ms;
    config.max_body_bytes = request.max_body_bytes;
    client_.SetConfig(config);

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
    aw::AsyncHttpClient::Callback callback = [shared_events]( const aw::AsyncHttpClientEvent& ev) {
        auto& events = *shared_events;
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

    if (!client_.Start(aw_request, std::move(callback))) {
        const auto error = client_.LastError();
        ESP_LOGE(TAG, "Start failed: %s (%s)", aw::HttpClientErrorToString(error),
                 client_.LastErrorMessage().c_str());
        if (shared_events->on_error) {
            shared_events->on_error(MapError(error));
        }
    }
}

void HttpClient::Cancel() { client_.Cancel(); }

void HttpClient::Close() { client_.Close(); }
