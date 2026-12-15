#include "net/udp_client.h"

#include <esp_log.h>

#include "net/net_util.h"

namespace {
const char* TAG = "NetUdp";
constexpr size_t kMaxDatagram = 2048;
// my-asyncudp 不支持绑定临时端口（端口 0 会被 Begin 拒绝），这里用固定的
// 本地端口。音频通道同一时刻只有一个，服务端按首个数据报的来源地址回发，
// 本地端口本身没有协议含义。
constexpr uint16_t kLocalPort = 54321;
}  // namespace

UdpClient::~UdpClient() { Disconnect(); }

void UdpClient::PacketThunk(void* arg, uint8_t* data, size_t len, const ip_addr_t& from,
                            uint16_t from_port) {
    (void)from;
    (void)from_port;
    auto* self = static_cast<UdpClient*>(arg);
    if (!self->on_message_ || data == nullptr) {
        return;
    }
    std::string payload(reinterpret_cast<const char*>(data), len);
    self->on_message_(payload);
}

void UdpClient::ErrorThunk(void* arg, err_t err) {
    (void)arg;
    ESP_LOGW(TAG, "UDP socket error: %d", static_cast<int>(err));
}

NetworkResult<> UdpClient::Connect(const std::string& host, int port) {
    Disconnect();

    if (port <= 0 || port > 65535) {
        return std::unexpected(NetworkError::InvalidArgument());
    }
    if (!ResolveIPv4(host, remote_)) {
        return std::unexpected(NetworkError::DnsFailed());
    }
    remote_port_ = static_cast<uint16_t>(port);

    socket_ = std::make_unique<AsyncUdp>(kLocalPort);
    socket_->SetPacketMax(kMaxDatagram);
    socket_->OnPacket(&UdpClient::PacketThunk, this);
    socket_->OnError(&UdpClient::ErrorThunk, this);
    if (!socket_->Begin(kLocalPort)) {
        ESP_LOGE(TAG, "Failed to open UDP socket (local port %u)",
                 static_cast<unsigned>(kLocalPort));
        socket_.reset();
        return std::unexpected(NetworkError::NetworkUnavailable());
    }

    connected_.store(true, std::memory_order_release);
    ESP_LOGI(TAG, "UDP channel -> %s:%d (local port %u)", host.c_str(), port,
             static_cast<unsigned>(socket_->LocalPort()));
    return {};
}

void UdpClient::Disconnect() {
    connected_.store(false, std::memory_order_release);
    if (socket_ != nullptr) {
        socket_->End();
        socket_.reset();
    }
    remote_port_ = 0;
}

int UdpClient::Send(const std::string& data) {
    if (!connected_.load(std::memory_order_acquire) || socket_ == nullptr) {
        return 0;
    }
    if (!socket_->SendTo(remote_, remote_port_, data.data(), data.size())) {
        return 0;
    }
    return static_cast<int>(data.size());
}

void UdpClient::OnMessage(std::function<void(const std::string& data)> callback) {
    on_message_ = std::move(callback);
}
