#include "net/wifi_network.h"

#include "net/http_client.h"
#include "net/mqtt_client.h"
#include "net/udp_client.h"
#include "net/websocket_client.h"

WifiNetwork& WifiNetwork::GetInstance() {
    static WifiNetwork network;
    return network;
}

std::unique_ptr<Http> WifiNetwork::CreateHttp(int connect_id) {
    (void)connect_id;
    return std::make_unique<HttpClient>();
}

std::unique_ptr<Udp> WifiNetwork::CreateUdp(int connect_id) {
    (void)connect_id;
    return std::make_unique<UdpClient>();
}

std::shared_ptr<Mqtt> WifiNetwork::CreateMqtt(int connect_id) {
    (void)connect_id;
    return std::make_shared<MqttClient>();
}

std::unique_ptr<WebSocket> WifiNetwork::CreateWebSocket(int connect_id) {
    (void)connect_id;
    return std::make_unique<WebSocketClient>();
}
