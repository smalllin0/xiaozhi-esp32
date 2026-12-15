#ifndef NETX_MQTT_CLIENT_H
#define NETX_MQTT_CLIENT_H

#include <atomic>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "my_mqtt.h"
#include "net/network_interface.h"

/// @brief 基于 my-mqtt（my::MqttClient）的 MQTT 适配层
///
/// 【与 my-mqtt 的分工】
///   my::MqttClient 自己负责 MQTT 3.1.1 的状态机（CONNECT/CONNACK、QoS0/1/2、
///   遗嘱、断线退避重连），这里只做三件事：
///     1. 把域名解析成 IPv4（组件要求上层先解析）；
///     2. 按端口判断要不要走 TLS（8883 / 443），SNI 用原域名；
///     3. 把组件的事件回调翻译成本工程的 Mqtt 接口。
///
/// 【线程模型】
///   组件回调都在 MyBackground 后台线程；Connect() 在调用线程上等 CONNACK
///   （最多 10s），所以不要在后台线程调用 Connect()。
class MqttClient : public Mqtt {
public:
    MqttClient();
    ~MqttClient() override;

    MqttClient(const MqttClient&) = delete;
    MqttClient& operator=(const MqttClient&) = delete;

    NetworkResult<> Connect(const std::string broker_address, int broker_port,
                            const std::string client_id, const std::string username,
                            const std::string password) override;
    void Disconnect() override;

    bool Publish(const std::string topic, const std::string payload, int qos = 0) override;
    bool Subscribe(const std::string topic, int qos = 0) override;
    bool Unsubscribe(const std::string topic) override;
    bool IsConnected() override;

    void OnConnected(std::function<void()> callback) override;
    void OnDisconnected(std::function<void()> callback) override;
    void OnMessage(
        std::function<void(const std::string& topic, const std::string& payload)> callback) override;
    void OnError(std::function<void(const std::string& error)> callback) override;

private:
    static void StateThunk(void* ctx, my::MqttClient::State state);
    static void ConnackThunk(void* ctx, bool accepted, uint8_t code);
    static void MessageThunk(void* ctx, const char* topic, const uint8_t* payload, size_t len);
    static void ErrorThunk(void* ctx, const char* message);

    my::MqttClient client_;
    SemaphoreHandle_t state_sem_{nullptr};
    std::atomic<bool> connected_{false};
    std::atomic<bool> disconnect_reported_{true};

    std::function<void()> on_connected_;
    std::function<void()> on_disconnected_;
    std::function<void(const std::string&, const std::string&)> on_message_;
    std::function<void(const std::string&)> on_error_;
};

#endif  // NETX_MQTT_CLIENT_H
