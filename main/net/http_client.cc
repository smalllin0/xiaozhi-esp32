#include "net/http_client.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include <esp_log.h>

#include "my_background.h"
#include "net/net_util.h"

namespace {
const char* TAG = "NetHttp";

constexpr uint64_t kMaxResponseBody = 64ull * 1024 * 1024;  // OTA 固件也要能过
constexpr int kConnectTimeoutMs = 10000;

bool HasRequestBody(const std::string& method) {
    return method == "POST" || method == "PUT" || method == "PATCH";
}

std::string ToUpper(std::string text) {
    for (auto& c : text) {
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    }
    return text;
}
}  // namespace

HttpClient::HttpClient() {
    limits_.max_body = kMaxResponseBody;
    limits_.max_aggregate = 0;  // 全部流式消费
    parser_.Init(aw::Direction::kResponse, limits_);
    parser_.SetAggregate(false);
}

HttpClient::~HttpClient() { Close(); }

void HttpClient::SetTimeout(int timeout_ms) { timeout_ms_ = timeout_ms; }

void HttpClient::SetHeader(const std::string& key, const std::string& value) {
    request_headers_.emplace_back(key, value);
}

void HttpClient::SetContent(std::string&& content) {
    content_ = std::move(content);
    has_content_ = true;
}

void HttpClient::SetKeepAlive(bool enable) { keep_alive_ = enable; }

void HttpClient::ResetState() {
    // 注意：只重置"响应侧"状态。请求头 / 请求体是调用方在 Open() 之前设好的
    // （SetHeader / SetContent），这里绝不能清，否则发出去的就是一个空请求。
    upload_mode_ = false;
    upload_finished_ = false;
    status_ = 0;
    reason_.clear();
    response_headers_.clear();
    content_length_ = 0;
    chunked_response_ = false;
    head_ready_ = false;
    done_ = false;
    failed_ = false;
    error_ = NetworkError();
    rx_.clear();
    rx_offset_ = 0;
    parser_.Init(aw::Direction::kResponse, limits_);
    parser_.SetAggregate(false);
}

bool HttpClient::SendRaw(const void* data, size_t len) {
    if (transport_ == nullptr) {
        return false;
    }
    if (len == 0) {
        return true;
    }
    if (!transport_->Append(data, len, net::kWriteCopy)) {
        ESP_LOGE(TAG, "transport append failed (%u bytes)", static_cast<unsigned>(len));
        return false;
    }
    transport_->Flush();
    return true;
}

bool HttpClient::SendHead(const std::string& method, const NetUrl& url) {
    std::string head;
    head.reserve(256 + url.path.size());
    head += method;
    head += ' ';
    head += url.path;
    head += " HTTP/1.1\r\nHost: ";
    head += url.host_header;
    head += "\r\n";

    for (const auto& header : request_headers_) {
        head += header.first;
        head += ": ";
        head += header.second;
        head += "\r\n";
    }

    if (has_content_) {
        head += "Content-Length: ";
        head += std::to_string(content_.size());
        head += "\r\n";
    } else if (HasRequestBody(method)) {
        // 边写边发：截图上传这类请求在 Open 时还不知道总长度
        upload_mode_ = true;
        head += "Transfer-Encoding: chunked\r\n";
    }

    head += "Connection: close\r\n\r\n";

    if (!SendRaw(head.data(), head.size())) {
        return false;
    }
    if (has_content_ && !content_.empty()) {
        return SendRaw(content_.data(), content_.size());
    }
    return true;
}

NetworkResult<> HttpClient::Open(const std::string& method, const std::string& url) {
    Close();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ResetState();
    }

    if (MyBackground::GetInstance().OnBackgroundThread()) {
        // 阻塞等待会与数据回调抢同一条线程
        ESP_LOGE(TAG, "HTTP request must not run on the background task");
        return std::unexpected(NetworkError::InvalidArgument());
    }

    NetUrl parsed;
    if (!ParseNetUrl(url, false, parsed)) {
        ESP_LOGE(TAG, "Invalid url: %s", url.c_str());
        return std::unexpected(NetworkError::InvalidArgument());
    }

    const std::string method_upper = ToUpper(method);
    if (!connector_.Open(parsed.host, parsed.port, parsed.tls, kConnectTimeoutMs)) {
        ESP_LOGE(TAG, "Connect failed: %s", connector_.LastError().c_str());
        return std::unexpected(NetworkError::ConnectFailed());
    }

    transport_ = connector_.transport();
    transport_->DataCallback(&HttpClient::DataThunk, this);
    transport_->ClosedCallback(&HttpClient::ClosedThunk, this);
    const uint16_t rx_timeout_s =
        static_cast<uint16_t>(timeout_ms_ > 0 ? std::max(timeout_ms_, 1000) / 1000 : 10);
    transport_->SetRxTimeout(rx_timeout_s);

    if (!SendHead(method_upper, parsed)) {
        Close();
        return std::unexpected(NetworkError::TransmitFailed());
    }

    if (!upload_mode_) {
        std::unique_lock<std::mutex> guard(mutex_);
        if (!WaitForResponseHeadLocked(guard)) {
            const NetworkError err = failed_ ? error_ : NetworkError::Timeout();
            guard.unlock();
            Close();
            return std::unexpected(err);
        }
    }
    return {};
}

bool HttpClient::WaitForResponseHeadLocked(std::unique_lock<std::mutex>& lock) {
    const auto deadline = std::chrono::milliseconds(timeout_ms_ > 0 ? timeout_ms_ : 10000);
    return cv_.wait_for(lock, deadline, [this]() { return head_ready_ || failed_ || done_; }) &&
           (head_ready_ || failed_);
}

void HttpClient::DataThunk(void* ctx, const uint8_t* data, size_t len) {
    static_cast<HttpClient*>(ctx)->HandleBytes(data, len);
}

void HttpClient::ClosedThunk(void* ctx) { static_cast<HttpClient*>(ctx)->HandleClosed(); }

void HttpClient::HandleBytes(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (failed_ || done_) {
        return;
    }

    auto result = parser_.Feed(data, len);
    for (;;) {
        switch (result) {
            case aw::HttpParser::Result::kHeadDone: {
                auto& message = parser_.Message();
                status_ = message.status;
                reason_ = message.reason;
                response_headers_.clear();
                for (size_t i = 0; i < message.HeaderCount(); ++i) {
                    response_headers_.push_back(message.HeaderAt(i));
                }
                content_length_ = message.content_length;
                chunked_response_ = message.body_mode == aw::BodyMode::kChunked;
                head_ready_ = true;
                cv_.notify_all();
                result = parser_.Resume();
                continue;
            }
            case aw::HttpParser::Result::kBodyChunk:
                rx_.append(reinterpret_cast<const char*>(parser_.ChunkData()), parser_.ChunkLen());
                cv_.notify_all();
                result = parser_.Resume();
                continue;
            case aw::HttpParser::Result::kDone:
                done_ = true;
                cv_.notify_all();
                break;
            case aw::HttpParser::Result::kError:
                failed_ = true;
                error_ = NetworkError::HttpFailed(static_cast<int>(parser_.Error()));
                ESP_LOGE(TAG, "HTTP parse error: %d", static_cast<int>(parser_.Error()));
                cv_.notify_all();
                break;
            case aw::HttpParser::Result::kNeedMore:
                break;
        }
        break;
    }

    parser_.KeepLeftover();
}

void HttpClient::HandleClosed() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!head_ready_ && !failed_) {
        failed_ = true;
        error_ = NetworkError::ServerDisconnected();
    }
    done_ = true;
    cv_.notify_all();
}

bool HttpClient::FinishUpload() {
    if (!upload_mode_ || upload_finished_) {
        return true;
    }
    static const char kLastChunk[] = "0\r\n\r\n";
    if (!SendRaw(kLastChunk, sizeof(kLastChunk) - 1)) {
        return false;
    }
    upload_finished_ = true;
    return true;
}

NetworkResult<int> HttpClient::Write(const char* buffer, size_t buffer_size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!upload_mode_) {
        return std::unexpected(NetworkError::InvalidArgument());
    }
    if (buffer_size == 0) {
        return 0;
    }

    char chunk_size[16] = {};
    const int size_len = snprintf(chunk_size, sizeof(chunk_size), "%x\r\n",
                                  static_cast<unsigned>(buffer_size));
    std::string frame;
    frame.reserve(static_cast<size_t>(size_len) + buffer_size + 2);
    frame.append(chunk_size, static_cast<size_t>(size_len));
    frame.append(buffer, buffer_size);
    frame.append("\r\n");

    if (!SendRaw(frame.data(), frame.size())) {
        return std::unexpected(NetworkError::TransmitFailed());
    }
    return static_cast<int>(buffer_size);
}

NetworkResult<int> HttpClient::GetStatusCode() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (upload_mode_ && !upload_finished_) {
        lock.unlock();
        if (!FinishUpload()) {
            return std::unexpected(NetworkError::TransmitFailed());
        }
        lock.lock();
    }

    if (!head_ready_ && !failed_ && !done_) {
        if (!WaitForResponseHeadLocked(lock)) {
            return std::unexpected(failed_ ? error_ : NetworkError::Timeout());
        }
    }
    if (failed_) {
        return std::unexpected(error_);
    }
    if (!head_ready_) {
        return std::unexpected(NetworkError::ServerDisconnected());
    }
    return status_;
}

NetworkResult<int> HttpClient::Read(char* buffer, size_t buffer_size) {
    if (buffer == nullptr || buffer_size == 0) {
        return std::unexpected(NetworkError::InvalidArgument());
    }

    std::unique_lock<std::mutex> lock(mutex_);
    const auto deadline = std::chrono::milliseconds(timeout_ms_ > 0 ? timeout_ms_ : 10000);

    for (;;) {
        if (rx_offset_ < rx_.size()) {
            const size_t available = rx_.size() - rx_offset_;
            const size_t count = std::min(available, buffer_size);
            std::memcpy(buffer, rx_.data() + rx_offset_, count);
            rx_offset_ += count;
            if (rx_offset_ == rx_.size()) {
                rx_.clear();
                rx_offset_ = 0;
            } else if (rx_offset_ > 4096) {
                rx_.erase(0, rx_offset_);
                rx_offset_ = 0;
            }
            return static_cast<int>(count);
        }
        if (failed_) {
            return std::unexpected(error_);
        }
        if (done_) {
            return 0;
        }
        if (!cv_.wait_for(lock, deadline, [this]() {
                return rx_offset_ < rx_.size() || failed_ || done_;
            })) {
            return std::unexpected(NetworkError::Timeout());
        }
    }
}

std::string HttpClient::GetResponseHeader(const std::string& key) const {
    for (const auto& header : response_headers_) {
        if (aw::IEquals(header.name, key)) {
            return header.value;
        }
    }
    return {};
}

size_t HttpClient::GetBodyLength() { return static_cast<size_t>(content_length_); }

std::string HttpClient::ReadAll() {
    std::string result;
    char buffer[1024];
    for (;;) {
        auto read = Read(buffer, sizeof(buffer));
        if (!read) {
            ESP_LOGE(TAG, "ReadAll failed: %s", read.error().ToString().c_str());
            break;
        }
        if (*read == 0) {
            break;
        }
        result.append(buffer, static_cast<size_t>(*read));
    }
    return result;
}

void HttpClient::Close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        done_ = true;
        cv_.notify_all();
    }
    if (transport_ != nullptr) {
        // 只摘回调；transport_ 归 connector_ 所有，由 connector_.Close() 统一关闭并释放。
        // 这里不能再 delete，否则和 connector_.Close() 里的 delete 构成 double free。
        transport_->DataCallback(nullptr, nullptr);
        transport_->ClosedCallback(nullptr, nullptr);
        transport_ = nullptr;
    }
    connector_.Close();
}
