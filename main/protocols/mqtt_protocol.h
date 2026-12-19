#ifndef MQTT_PROTOCOL_H
#define MQTT_PROTOCOL_H

#include <esp_timer.h>
#include <cJSON.h>
#include <psa/crypto.h>

#include "net/network_interface.h"
#include "protocol.h"
#include "udp_probe.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#define MQTT_PING_INTERVAL_SECONDS 90
#define MQTT_RECONNECT_INTERVAL_MS 60000

class MqttProtocol : public Protocol {
public:
    MqttProtocol();
    ~MqttProtocol() override;

    void StartAsync(OpDone done = nullptr) override;
    void OpenAudioChannelAsync(OpDone done = nullptr) override;
    void CloseAudioChannel(bool send_goodbye = true) override;

    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool IsAudioChannelOpened() const override;
    void ProcessPending() override;

private:
    std::string subscribe_topic_;
    std::string publish_topic_;

    mutable std::mutex channel_mutex_;
    std::mutex crypto_mutex_;
    std::shared_ptr<Mqtt> mqtt_;
    std::shared_ptr<Udp> udp_;
    psa_key_id_t aes_key_id_ = PSA_KEY_ID_NULL;
    std::string aes_nonce_;
    std::string udp_server_;
    int udp_port_ = 0;
    uint32_t local_sequence_ = 0;
    uint32_t remote_sequence_ = 0;
    esp_timer_handle_t reconnect_timer_{nullptr};
    esp_timer_handle_t hello_timer_{nullptr};
    esp_timer_handle_t probe_timer_{nullptr};

    OperationHandle start_handle_{kInvalidOperation};
    OperationHandle open_handle_{kInvalidOperation};
    uint64_t open_generation_{0};

    struct HelloTimerCtx {
        MqttProtocol* self;
        std::weak_ptr<std::atomic<bool>> alive;
    } hello_timer_ctx_;

    struct ProbeChannel {
        explicit ProbeChannel(const uint8_t* ssrc) : probe(ssrc) {}
        ~ProbeChannel() {
            if (key != PSA_KEY_ID_NULL) {
                psa_destroy_key(key);
            }
        }
        UdpProbe probe;
        psa_key_id_t key = PSA_KEY_ID_NULL;
        std::atomic<bool> receiving_pong{false};
    };
    std::shared_ptr<ProbeChannel> probe_channel_;
    uint64_t channel_generation_ = 0;
    std::atomic<bool> awaiting_hello_{false};
    std::atomic<bool> hello_valid_{false};

    static void HelloTimerThunk(void* arg);
    void OnHelloTimeout();
    void FinishStart(const OpResult& result);
    void FinishOpen(const OpResult& result);
    OpResult SetupUdpChannel();

    void ArmProbeTimer(int64_t due);
    void ReceivePong(const std::shared_ptr<ProbeChannel>& channel, const std::string& data);

    void ParseServerHello(const cJSON* root);
    bool DecodeHexString(const std::string& hex_string, std::string& decoded);
    bool CryptAesCtr(const uint8_t* input, size_t input_size, const uint8_t* nonce,
                     uint8_t* output);

    bool SendText(const std::string& text) override;
    std::string GetHelloMessage();
};

#endif  // MQTT_PROTOCOL_H
