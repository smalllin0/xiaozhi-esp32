#include "net/net_connector.h"

#include <esp_log.h>

#include <utility>

#include "net/net_util.h"  // InitTlsClient

namespace {
const char* TAG = "NetConnector";
}  // namespace

NetConnector::~NetConnector() { Close(); }

void NetConnector::ReadyThunk(void* ctx, net::ITransport* transport) {
    auto* self = static_cast<NetConnector*>(ctx);
    self->transport_ = transport;
    if (self->pending_done_) {
        auto done = std::move(self->pending_done_);
        self->pending_done_ = nullptr;
        done(transport, NetworkError{});
    }
}

void NetConnector::FailThunk(void* ctx, err_t err) {
    auto* self = static_cast<NetConnector*>(ctx);
    if (self->pending_done_) {
        auto done = std::move(self->pending_done_);
        self->pending_done_ = nullptr;
        const auto error = self->tls_ ? NetworkError::TlsFailed(static_cast<int>(err))
                                      : NetworkError::ConnectFailed(static_cast<int>(err));
        done(nullptr, error);
    }
}

void NetConnector::OpenAsync(const std::string& hostname, const ip_addr_t& addr, uint16_t port,
                             bool tls, OpenDone done) {
    Close();
    pending_done_ = std::move(done);

    if (tls) {
        if (!InitTlsClient()) {
            auto error = NetworkError::TlsFailed();
            if (pending_done_) {
                auto cb = std::move(pending_done_);
                pending_done_ = nullptr;
                cb(nullptr, error);
            }
            return;
        }
        tls_ = std::make_unique<AsyncTlsClient>(hostname.c_str());
        tls_->OnReady(&NetConnector::ReadyThunk, this);
        tls_->OnFail(&NetConnector::FailThunk, this);
        if (!tls_->Connect(addr, port)) {
            auto error = NetworkError::TlsFailed();
            if (pending_done_) {
                auto cb = std::move(pending_done_);
                pending_done_ = nullptr;
                cb(nullptr, error);
            }
        }
    } else {
        plain_ = std::make_unique<AsyncClient>();
        plain_->OnReady(&NetConnector::ReadyThunk, this);
        plain_->OnFail(&NetConnector::FailThunk, this);
        plain_->SetNoDelay(true);
        if (!plain_->Connect(addr, port)) {
            auto error = NetworkError::ConnectFailed();
            if (pending_done_) {
                auto cb = std::move(pending_done_);
                pending_done_ = nullptr;
                cb(nullptr, error);
            }
        }
    }
}

void NetConnector::Close() {
    // 先摘掉回调：关闭过程中底层可能触发 OnFail，不能让它回调上层已完成的一次连接
    pending_done_ = nullptr;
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
