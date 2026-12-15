#ifndef NETX_HTTP_CLIENT_H
#define NETX_HTTP_CLIENT_H

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "aw/HttpParser.h"
#include "net/net_connector.h"
#include "net/net_util.h"
#include "net/network_interface.h"

/// @brief 基于 my-asynctcp / my-tls 的同步 HTTP/1.1 客户端
///
/// 【为什么不用 aw::HttpClient】
///   aw::HttpClient 会把整个响应体聚合进内存（方便 JSON 场景），但本工程有
///   两类必须流式处理的调用：OTA 固件（几 MB 直接写 flash）和通知音频
///   （Ogg 边下边解）。这里只借它的解析器 aw::HttpParser，body 通过
///   Read() 分段取走，内存占用与响应体长度无关。
///
/// 【线程模型】
///   - Open/Write/Read/Close 是同步语义，**不能在 MyBackground 后台线程上调用**：
///     数据回调由后台线程驱动，在后台线程里等自己会卡死。
///   - 上传（Transfer-Encoding: chunked）时 Open() 不等响应头，
///     第一次 GetStatusCode()/Read() 才收尾并等响应。
class HttpClient : public Http {
public:
    HttpClient();
    ~HttpClient() override;

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    void SetTimeout(int timeout_ms) override;
    void SetHeader(const std::string& key, const std::string& value) override;
    void SetContent(std::string&& content) override;
    void SetKeepAlive(bool enable) override;

    NetworkResult<> Open(const std::string& method, const std::string& url) override;
    void Close() override;

    NetworkResult<int> Read(char* buffer, size_t buffer_size) override;
    NetworkResult<int> Write(const char* buffer, size_t buffer_size) override;
    NetworkResult<int> GetStatusCode() override;
    std::string GetResponseHeader(const std::string& key) const override;
    size_t GetBodyLength() override;
    std::string ReadAll() override;

private:
    static void DataThunk(void* ctx, const uint8_t* data, size_t len);
    static void ClosedThunk(void* ctx);

    void HandleBytes(const uint8_t* data, size_t len);
    void HandleClosed();
    void ResetState();
    bool SendRaw(const void* data, size_t len);
    bool SendHead(const std::string& method, const NetUrl& url);
    bool FinishUpload();
    bool WaitForResponseHeadLocked(std::unique_lock<std::mutex>& lock);

    NetConnector connector_;
    net::ITransport* transport_{nullptr};

    // 请求侧
    std::vector<std::pair<std::string, std::string>> request_headers_;
    std::string content_;
    bool has_content_{false};
    bool upload_mode_{false};      ///< true = 请求体走 chunked（边算边发）
    bool upload_finished_{false};
    int timeout_ms_{10000};
    bool keep_alive_{false};

    // 响应侧
    aw::HttpParser parser_;
    aw::HttpLimits limits_;
    int status_{0};
    std::string reason_;
    std::vector<aw::Header> response_headers_;
    uint64_t content_length_{0};
    bool chunked_response_{false};
    bool head_ready_{false};
    bool done_{false};
    bool failed_{false};
    NetworkError error_;

    // 接收缓冲：背景线程写、调用线程读
    std::string rx_;
    size_t rx_offset_{0};
    std::mutex mutex_;
    std::condition_variable cv_;
};

#endif  // NETX_HTTP_CLIENT_H
