#include "net/net_connector.h"

#include <esp_log.h>

#include "net/net_util.h"

namespace {
const char* TAG = "NetConnector";
}

NetConnector::~NetConnector() {
    Close();
    if (done_ != nullptr) {
        vSemaphoreDelete(done_);
        done_ = nullptr;
    }
}

void NetConnector::ReadyThunk(void* ctx, net::ITransport* transport) {
    auto* self = static_cast<NetConnector*>(ctx);
    self->transport_ = transport;
    if (self->done_ != nullptr) {
        xSemaphoreGive(self->done_);
    }
}

void NetConnector::FailThunk(void* ctx, err_t err) {
    auto* self = static_cast<NetConnector*>(ctx);
    self->failed_ = true;
    self->fail_code_ = err;
    if (self->done_ != nullptr) {
        xSemaphoreGive(self->done_);
    }
}

bool NetConnector::Open(const std::string& host, uint16_t port, bool tls, int timeout_ms) {
    Close();
    failed_ = false;
    fail_code_ = 0;
    error_.clear();

    if (done_ == nullptr) {
        done_ = xSemaphoreCreateBinary();
        if (done_ == nullptr) {
            error_ = "semaphore allocation failed";
            return false;
        }
    } else {
        xSemaphoreTake(done_, 0);
    }

    ip_addr_t addr{};
    if (!ResolveIPv4(host, addr)) {
        error_ = "dns failed: " + host;
        return false;
    }

    if (tls) {
        if (!InitTlsClient()) {
            error_ = "tls client init failed";
            return false;
        }
        tls_ = std::make_unique<AsyncTlsClient>(host.c_str());
        tls_->OnReady(&NetConnector::ReadyThunk, this);
        tls_->OnFail(&NetConnector::FailThunk, this);
        if (!tls_->Connect(addr, port)) {
            error_ = "tls connect rejected locally";
            Close();
            return false;
        }
    } else {
        plain_ = std::make_unique<AsyncClient>();
        plain_->OnReady(&NetConnector::ReadyThunk, this);
        plain_->OnFail(&NetConnector::FailThunk, this);
        plain_->SetNoDelay(true);
        if (!plain_->Connect(addr, port)) {
            error_ = "tcp connect rejected locally";
            Close();
            return false;
        }
    }

    const TickType_t ticks = pdMS_TO_TICKS(timeout_ms > 0 ? timeout_ms : 10000);
    if (xSemaphoreTake(done_, ticks) != pdTRUE) {
        error_ = "connect timeout: " + host + ":" + std::to_string(port);
        Close();
        return false;
    }

    if (transport_ == nullptr) {
        error_ = "connect failed: " + host + ":" + std::to_string(port) +
                 " (err=" + std::to_string(static_cast<int>(fail_code_)) + ")";
        Close();
        return false;
    }

    ESP_LOGI(TAG, "%s connected: %s:%u", tls ? "tls" : "tcp", host.c_str(),
             static_cast<unsigned>(port));
    return true;
}

void NetConnector::Close() {
    if (transport_ != nullptr) {
        // 先摘业务回调再半关闭：删掉包装之后底层连接由 End() 统一等回收。
        transport_->DataCallback(nullptr, nullptr);
        transport_->ClosedCallback(nullptr, nullptr);
        transport_->Close();
    }
    // 先销毁 AsyncClient/AsyncTlsClient（内部 End() 会等连接回收完），
    // 再释放 transport 包装。反过来的话后台线程还在扫这条连接时就被 delete 了。
    plain_.reset();
    tls_.reset();
    if (transport_ != nullptr) {
        delete transport_;
        transport_ = nullptr;
    }
}
