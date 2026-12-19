#ifndef NETX_HTTP_CLIENT_H
#define NETX_HTTP_CLIENT_H

#include <memory>

#include "aw/AsyncHttpClient.h"
#include "net/network_interface.h"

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
    static NetworkError MapError(aw::HttpClientError error);

    aw::AsyncHttpClient client_;
};

#endif  // NETX_HTTP_CLIENT_H
