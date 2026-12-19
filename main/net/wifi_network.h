#ifndef NETX_WIFI_NETWORK_H
#define NETX_WIFI_NETWORK_H

#include "net/network_interface.h"

/// @brief WiFi 板的网络工厂
///
/// 板级只负责给出"造连接的入口"，具体传输由 net/ 下的实现决定；
/// 这样板级代码不再依赖任何具体网络组件（原来依赖 esp-ml307 的 EspNetwork）。
/// ota/mcp_tools/notify_player/app 等上层代码，只需要依赖 net/network_interface.h
/// ———— 板级不再依赖具体组件
class WifiNetwork : public NetworkInterface {
public:
    static WifiNetwork& GetInstance();

    std::unique_ptr<Http> CreateHttp(int connect_id = -1) override;
    std::unique_ptr<Udp> CreateUdp(int connect_id = -1) override;
    std::shared_ptr<Mqtt> CreateMqtt(int connect_id = -1) override;
    std::unique_ptr<WebSocket> CreateWebSocket(int connect_id = -1) override;

private:
    WifiNetwork() = default;
};

#endif  // NETX_WIFI_NETWORK_H
