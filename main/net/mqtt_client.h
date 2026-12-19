#ifndef NETX_MQTT_CLIENT_H
#define NETX_MQTT_CLIENT_H

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "my_mqtt.h"
#include "net/network_interface.h"

/// @brief 基于 my-mqtt 0.5.0（my::MqttClient）的 MQTT 适配层
///
/// 【与组件的分工】
///   my::MqttClient 自己负责 MQTT 3.1.1 的状态机（CONNECT/CONNACK、QoS0/1/2、
///   遗嘱、断线退避重连）；Events 是 std::function，回调都在 MyBackground 线程。
///   本层只做三件事：
///     1. 把域名解析成 IPv4（组件要求上层先解析）；
///     2. 按端口判断要不要走 TLS（8883 / 443），SNI 用原域名；
///     3. 把组件事件翻译成本工程的 Mqtt 接口。
///
/// 【线程模型】
///   - 连接走 ConnectAsync()：DNS 解析放到一个短 task（getaddrinfo 阻塞），
///     完成后投递回 bg 调 Begin()；连接结果由组件的一次性 on_connect_done 回调交付，
///     全程无等待、无常驻 task。
///   - 组件回调都在 bg 线程执行，不要在其中做阻塞操作。
class MqttClient : public Mqtt, public std::enable_shared_from_this<MqttClient> {
public:
    MqttClient();
    ~MqttClient() override;

    MqttClient(const MqttClient&)            = delete;
    MqttClient& operator=(const MqttClient&) = delete;

    void ConnectAsync(const std::string broker_address, int broker_port,
                      const std::string client_id, const std::string username,
                      const std::string password, MqttEvents events, ConnectDone done) override;
    void Disconnect() override;

    bool Publish(const std::string topic, const std::string payload, int qos = 0) override;
    bool Subscribe(const std::string topic, int qos = 0) override;
    bool Unsubscribe(const std::string topic) override;
    bool IsConnected() override;

private:
    /// @brief 一次连接尝试的一次性收口：on_connect_done / Begin 失败 / Disconnect 都只通知一次
    struct ConnectWait {
        ConnectDone done;
        bool fired{false};

        void Fire(const NetworkError& e) {
            if (fired) {
                return;
            }
            fired = true;
            if (done) {
                done(e);
            }
        }
    };
    using WaitPtr = std::shared_ptr<ConnectWait>;

    /// @brief DNS task 的参数；task 结束后所有权转给 RunBegin / FreeBegin
    struct ConnectCtx {
        std::shared_ptr<MqttClient> self;
        std::string host;               // 原域名，TLS 的 SNI / 证书名
        std::string ip;                 // DNS 解析结果
        int port{1883};
        std::string client_id;
        std::string username;
        std::string password;
        MqttEvents events;
        ConnectDone done;
        NetworkError error;
    };

    static void DnsTaskFn(void* arg);   // task：DNS + 字段校验，投递回 bg
    static bool RunBegin(void* arg);    // bg：组装 Config/Events 并 Begin
    static void FreeBegin(void* arg);   // bg 投递失败时收口
    void BeginOnBackground(ConnectCtx& ctx);

    my::MqttClient client_;
    std::atomic<bool> connected_{false};
    std::atomic<bool> disconnect_reported_{true};
    std::mutex wait_mutex_;
    WaitPtr pending_wait_;

    MqttEvents events_;                 // 连接事件
};

#endif  // NETX_MQTT_CLIENT_H
