#ifndef NETX_HTTP_CLIENT_H
#define NETX_HTTP_CLIENT_H

#include <atomic>
#include <memory>
#include <string>

#include "aw/AsyncHttpClient.h"
#include "net/network_interface.h"

namespace netx {

/// @brief 共享 HTTP client 的空闲连接回收时间
inline constexpr int kHttpKeepAliveIdleMs = 120000;

/// @brief 取一个按 URL + 配置分桶的共享 HTTP client。
///
/// 池在进程生命周期内存活；每个桶的 client 配置固定，避免并发请求互相改写
/// timeout/max_body。只有空闲 client 会被复用，并发时新建另一个以避免 Cancel 串台。
/// aw::AsyncHttpClient 内部会在 kDone 后保留连接，空闲到期回收。
std::shared_ptr<aw::AsyncHttpClient> AcquireHttpClient(const std::string& url,
                                                       const aw::HttpClientConfig& config);

}  // namespace netx

/// @brief xiaozhi 的 Http 异步门面
///
/// 直接把 aw::AsyncHttpClient 的事件映射成 HttpEvents，不做任何 body 聚合。
/// Start/Cancel/Close 均可在 MyBackground 线程直接调用；回调也在 bg 上执行。
class HttpClient : public Http {
public:
    HttpClient();
    ~HttpClient() override;

    HttpClient(const HttpClient&)            = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    void Start(const HttpRequest& request, HttpEvents events) override;
    void Cancel() override;
    void Close() override;

private:
    struct HttpState {
        std::atomic<bool> active{false};
    };

    static NetworkError MapError(aw::HttpClientError error);

    std::shared_ptr<aw::AsyncHttpClient> client_;
    std::shared_ptr<HttpState> state_;
};

#endif  // NETX_HTTP_CLIENT_H
