#include "mqtt_protocol.h"
#include "application.h"
#include "board.h"
#include "my_nvs.h"

#include <esp_log.h>
#include <esp_random.h>
#include <arpa/inet.h>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <new>
#include <system_error>
#include "assets/lang_config.h"

#define TAG "MQTT"

namespace {
constexpr int64_t kHelloTimeoutUs = 10 * 1000 * 1000;

inline int CharToHex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}
}  // namespace

MqttProtocol::MqttProtocol() {
    hello_timer_ctx_ = HelloTimerCtx{this, AliveToken()};
    esp_timer_create_args_t hello_args = {
        .callback = &MqttProtocol::HelloTimerThunk,
        .arg = &hello_timer_ctx_,
        .name = "mqtt_hello",
    };
    esp_timer_create(&hello_args, &hello_timer_);

    esp_timer_create_args_t reconnect_args = {
        .callback = [](void* arg) {
            auto* self = static_cast<MqttProtocol*>(arg);
            self->StartAsync(nullptr);
        },
        .arg = this,
        .name = "mqtt_reconnect",
    };
    esp_timer_create(&reconnect_args, &reconnect_timer_);
}

MqttProtocol::~MqttProtocol() {
    CancelAllOperations(false);
    if (hello_timer_ != nullptr) {
        esp_timer_stop(hello_timer_);
        esp_timer_delete(hello_timer_);
        hello_timer_ = nullptr;
    }
    if (reconnect_timer_ != nullptr) {
        esp_timer_stop(reconnect_timer_);
        esp_timer_delete(reconnect_timer_);
        reconnect_timer_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        if (probe_timer_ != nullptr) {
            esp_timer_stop(probe_timer_);
            esp_timer_delete(probe_timer_);
            probe_timer_ = nullptr;
        }
        probe_channel_.reset();
        udp_.reset();
    }
    mqtt_.reset();
    {
        std::lock_guard<std::mutex> lock(crypto_mutex_);
        if (aes_key_id_ != PSA_KEY_ID_NULL) {
            psa_destroy_key(aes_key_id_);
            aes_key_id_ = PSA_KEY_ID_NULL;
        }
    }
}

void MqttProtocol::FinishStart(const OpResult& result) {
    if (start_handle_ == kInvalidOperation) {
        return;
    }
    auto handle = start_handle_;
    start_handle_ = kInvalidOperation;
    CompleteOperation(handle, result);
}

void MqttProtocol::FinishOpen(const OpResult& result) {
    if (open_handle_ == kInvalidOperation) {
        return;
    }
    auto handle = open_handle_;
    open_handle_ = kInvalidOperation;
    if (hello_timer_ != nullptr) {
        esp_timer_stop(hello_timer_);
    }
    CompleteOperation(handle, result);
}

void MqttProtocol::HelloTimerThunk(void* arg) {
    auto* ctx = static_cast<HelloTimerCtx*>(arg);
    auto* self = ctx->self;
    auto alive = ctx->alive;
    self->PostTask([self, alive]() {
        if (auto token = alive.lock(); token && *token) {
            self->OnHelloTimeout();
        }
    });
}

void MqttProtocol::OnHelloTimeout() {
    if (open_handle_ == kInvalidOperation) {
        return;
    }
    ESP_LOGE(TAG, "Failed to receive server hello");
    SetError(Lang::Strings::SERVER_TIMEOUT);
    FinishOpen(ProtocolFail(ProtocolError::kTimeout, "server hello timeout"));
}

void MqttProtocol::StartAsync(OpDone done) {
    if (start_handle_ != kInvalidOperation) {
        CancelOperation(start_handle_);
        start_handle_ = kInvalidOperation;
    }
    auto handle = BeginOperation(OpKind::kStart, std::move(done));
    start_handle_ = handle;

    MyNVS settings("mqtt", NVS_READONLY);
    auto endpoint = [&]() {
        std::string v;
        settings.read("endpoint", v);
        return v;
    }();
    auto client_id = [&]() {
        std::string v;
        settings.read("client_id", v);
        return v;
    }();
    auto username = [&]() {
        std::string v;
        settings.read("username", v);
        return v;
    }();
    auto password = [&]() {
        std::string v;
        settings.read("password", v);
        return v;
    }();
    int keepalive_interval = [&]() {
        int32_t v = 240;
        settings.read("keepalive", v);
        return v;
    }();
    publish_topic_ = [&]() {
        std::string v;
        settings.read("publish_topic", v);
        return v;
    }();
    subscribe_topic_ = [&]() {
        std::string v;
        settings.read("subscribe_topic", v);
        return v;
    }();

    if (endpoint.empty()) {
        ESP_LOGW(TAG, "MQTT endpoint is not specified");
        SetError(Lang::Strings::SERVER_NOT_FOUND);
        FinishStart(ProtocolFail(ProtocolError::kInvalidState, "mqtt endpoint is empty"));
        return;
    }

    auto network = Board::GetInstance().GetNetwork();
    mqtt_ = network->CreateMqtt(0);
    if (mqtt_ == nullptr) {
        FinishStart(ProtocolFail(ProtocolError::kOutOfMemory, "failed to create mqtt client"));
        return;
    }
    mqtt_->SetKeepAlive(keepalive_interval);

    MqttEvents events;
    events.on_disconnected = [this]() {
        if (on_disconnected_ != nullptr) {
            on_disconnected_();
        }
        ESP_LOGI(TAG, "MQTT disconnected, schedule reconnect in %d seconds",
                 MQTT_RECONNECT_INTERVAL_MS / 1000);
        esp_timer_start_once(reconnect_timer_, MQTT_RECONNECT_INTERVAL_MS * 1000);
    };

    events.on_connected = [this]() {
        if (on_connected_ != nullptr) {
            on_connected_();
        }
        esp_timer_stop(reconnect_timer_);
    };

    events.on_message = [this](const std::string& topic, const std::string& payload) {
        (void)topic;
        cJSON* root = cJSON_Parse(payload.c_str());
        if (root == nullptr) {
            ESP_LOGE(TAG, "Failed to parse json message %s", payload.c_str());
            return;
        }
        cJSON* type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGE(TAG, "Message type is invalid");
            cJSON_Delete(root);
            return;
        }
        if (strcmp(type->valuestring, "hello") == 0) {
            ParseServerHello(root);
        } else if (strcmp(type->valuestring, "goodbye") == 0) {
            auto session_id = cJSON_GetObjectItem(root, "session_id");
            ESP_LOGI(TAG, "Received goodbye message, session_id: %s",
                     cJSON_IsString(session_id) ? session_id->valuestring : "null");
            if (cJSON_IsString(session_id) && session_id_ == session_id->valuestring) {
                auto weak = AliveToken();
                PostTask([this, weak]() {
                    if (auto token = weak.lock(); token && *token) {
                        CloseAudioChannel(false);
                    }
                });
            }
        } else if (on_incoming_json_ != nullptr) {
            on_incoming_json_(root);
        }
        cJSON_Delete(root);
        last_incoming_time_ = std::chrono::steady_clock::now();
    };

    std::string broker_address;
    int broker_port = 8883;
    size_t pos = endpoint.find(':');
    if (pos != std::string::npos) {
        broker_address = endpoint.substr(0, pos);
        auto port_str = endpoint.substr(pos + 1);
        int parsed_port = 0;
        auto [ptr, ec] =
            std::from_chars(port_str.data(), port_str.data() + port_str.size(), parsed_port);
        if (ec == std::errc() && ptr == port_str.data() + port_str.size() && parsed_port > 0 &&
            parsed_port <= UINT16_MAX) {
            broker_port = parsed_port;
        } else {
            ESP_LOGW(TAG, "Invalid port in MQTT endpoint \"%s\", using %d", endpoint.c_str(),
                     broker_port);
        }
    } else {
        broker_address = endpoint;
    }

    ESP_LOGI(TAG, "Connecting to endpoint %s:%d", broker_address.c_str(), broker_port);
    auto weak = AliveToken();
    mqtt_->ConnectAsync(broker_address, broker_port, client_id, username, password,
                        std::move(events), [this, weak, handle](const NetworkError& error) {
                            auto token = weak.lock();
                            if (!token || !*token || handle != start_handle_) {
                                return;
                            }
                            PostTask([this, weak, handle, error]() {
                                auto alive = weak.lock();
                                if (!alive || !*alive || handle != start_handle_) {
                                    return;
                                }
                                if (error != NetworkError{}) {
                                    ESP_LOGE(TAG, "Failed to connect to endpoint: %s",
                                             error.ToString().c_str());
                                    SetError(Lang::Strings::SERVER_NOT_CONNECTED);
                                    FinishStart(ProtocolFail(ProtocolErrorFromNetwork(error.code),
                                                             error.ToString()));
                                    return;
                                }
                                ESP_LOGI(TAG, "Connected to endpoint");
                                if (!subscribe_topic_.empty()) {
                                    const bool ok = mqtt_->Subscribe(subscribe_topic_, 1);
                                    ESP_LOGI(TAG, "Subscribe %s -> %s", subscribe_topic_.c_str(),
                                             ok ? "queued" : "failed");
                                }
                                FinishStart(ProtocolOk());
                            });
                        });
}

bool MqttProtocol::SendText(const std::string& text) {
    if (publish_topic_.empty() || mqtt_ == nullptr) {
        return false;
    }
    if (!mqtt_->Publish(publish_topic_, text)) {
        ESP_LOGE(TAG, "Failed to publish message: %s", text.c_str());
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }
    return true;
}

bool MqttProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    constexpr size_t kAudioHeaderSize = 16;

    std::shared_ptr<Udp> udp;
    std::string nonce;
    uint32_t sequence;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        if (udp_ == nullptr) {
            return false;
        }
        if (aes_nonce_.size() != kAudioHeaderSize || packet->payload.size() > UINT16_MAX) {
            ESP_LOGE(TAG, "Invalid AES nonce or audio payload length: %zu", packet->payload.size());
            return false;
        }
        udp = udp_;
        nonce = aes_nonce_;
        sequence = htonl(++local_sequence_);
    }

    const uint16_t payload_len = htons(static_cast<uint16_t>(packet->payload.size()));
    const uint32_t timestamp = htonl(packet->timestamp);
    memcpy(nonce.data() + 2, &payload_len, sizeof(payload_len));
    memcpy(nonce.data() + 8, &timestamp, sizeof(timestamp));
    memcpy(nonce.data() + 12, &sequence, sizeof(sequence));

    std::string encrypted;
    encrypted.resize(nonce.size() + packet->payload.size());
    memcpy(encrypted.data(), nonce.data(), nonce.size());
    if (!CryptAesCtr(reinterpret_cast<const uint8_t*>(packet->payload.data()),
                     packet->payload.size(), reinterpret_cast<const uint8_t*>(nonce.data()),
                     reinterpret_cast<uint8_t*>(&encrypted[nonce.size()]))) {
        ESP_LOGE(TAG, "Failed to encrypt audio data");
        return false;
    }
    return udp->Send(encrypted) > 0;
}

void MqttProtocol::CloseAudioChannel(bool send_goodbye) {
    awaiting_hello_ = false;
    FinishOpen(ProtocolFail(ProtocolError::kCancelled, "audio channel closed"));

    std::shared_ptr<Udp> udp;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        ++channel_generation_;
        probe_channel_.reset();
        if (probe_timer_ != nullptr) {
            esp_timer_stop(probe_timer_);
        }
        udp = std::move(udp_);
    }
    udp.reset();

    if (send_goodbye) {
        std::string message = "{\"session_id\":\"" + session_id_ + "\",\"type\":\"goodbye\"}";
        SendText(message);
    }
    if (on_audio_channel_closed_ != nullptr) {
        on_audio_channel_closed_();
    }
}

void MqttProtocol::OpenAudioChannelAsync(OpDone done) {
    if (open_handle_ != kInvalidOperation) {
        CancelOperation(open_handle_);
        open_handle_ = kInvalidOperation;
    }
    auto handle = BeginOperation(OpKind::kOpenAudio, std::move(done));
    open_handle_ = handle;
    auto weak = AliveToken();

    auto proceed = [this, weak, handle]() {
        auto token = weak.lock();
        if (!token || !*token || handle != open_handle_) {
            return;
        }
        error_occurred_ = false;
        session_id_ = "";

        uint64_t generation;
        std::shared_ptr<Udp> previous_udp;
        {
            std::lock_guard<std::mutex> lock(channel_mutex_);
            generation = ++channel_generation_;
            open_generation_ = generation;
            probe_channel_.reset();
            previous_udp = std::move(udp_);
        }
        previous_udp.reset();
        if (probe_timer_ != nullptr) {
            esp_timer_stop(probe_timer_);
        }
        hello_valid_ = false;
        awaiting_hello_ = true;

        if (!SendText(GetHelloMessage())) {
            FinishOpen(ProtocolFail(ProtocolError::kProtocolError, "failed to send hello"));
            return;
        }
        if (hello_timer_ != nullptr) {
            esp_timer_start_once(hello_timer_, kHelloTimeoutUs);
        }
    };

    if (mqtt_ != nullptr && mqtt_->IsConnected()) {
        proceed();
        return;
    }

    ESP_LOGI(TAG, "MQTT is not connected, try to connect now");
    StartAsync([this, weak, handle, proceed](const OpResult& result) {
        auto token = weak.lock();
        if (!token || !*token) {
            return;
        }
        PostTask([this, weak, handle, proceed, result]() {
            auto alive = weak.lock();
            if (!alive || !*alive || handle != open_handle_) {
                return;
            }
            if (!result.ok) {
                FinishOpen(ProtocolFail(result.error, result.message, result.detail));
                return;
            }
            proceed();
        });
    });
}

std::string MqttProtocol::GetHelloMessage() {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", 3);
    cJSON_AddStringToObject(root, "transport", "udp");
    AddClientCapabilities(root);
    cJSON* audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(root, "audio_params", audio_params);
    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str != nullptr ? json_str : "{}");
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

OpResult MqttProtocol::SetupUdpChannel() {
    uint64_t generation;
    std::shared_ptr<ProbeChannel> probe;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        if (channel_generation_ != open_generation_) {
            return ProtocolFail(ProtocolError::kInvalidState, "stale hello");
        }
        generation = channel_generation_;
        probe = probe_channel_;
    }

    auto network = Board::GetInstance().GetNetwork();
    auto udp = network->CreateUdp(2);
    if (udp == nullptr) {
        return ProtocolFail(ProtocolError::kOutOfMemory, "failed to create udp channel");
    }
    udp->OnMessage([this, generation, probe](const std::string& data) {
        if (!data.empty() && static_cast<uint8_t>(data[0]) == 0x03) {
            ReceivePong(probe, data);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(channel_mutex_);
            if (generation != channel_generation_) {
                return;
            }
        }
        constexpr size_t kAudioHeaderSize = 16;
        if (data.size() < kAudioHeaderSize) {
            ESP_LOGE(TAG, "Invalid audio packet size: %zu", data.size());
            return;
        }
        if (static_cast<uint8_t>(data[0]) != 0x01) {
            ESP_LOGE(TAG, "Invalid audio packet type: %x", static_cast<unsigned char>(data[0]));
            return;
        }
        uint16_t payload_len = 0;
        uint32_t timestamp = 0;
        uint32_t sequence = 0;
        memcpy(&payload_len, data.data() + 2, sizeof(payload_len));
        memcpy(&timestamp, data.data() + 8, sizeof(timestamp));
        memcpy(&sequence, data.data() + 12, sizeof(sequence));
        payload_len = ntohs(payload_len);
        timestamp = ntohl(timestamp);
        sequence = ntohl(sequence);
        if (data.size() != kAudioHeaderSize + payload_len) {
            ESP_LOGE(TAG, "Audio payload length mismatch");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(channel_mutex_);
            if (sequence <= remote_sequence_) {
                return;
            }
            if (sequence != remote_sequence_ + 1) {
                ESP_LOGW(TAG, "Received audio packet with wrong sequence");
            }
        }
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = server_sample_rate_;
        packet->frame_duration = server_frame_duration_;
        packet->timestamp = timestamp;
        packet->payload.resize(payload_len);
        if (!CryptAesCtr(reinterpret_cast<const uint8_t*>(data.data() + kAudioHeaderSize),
                         payload_len, reinterpret_cast<const uint8_t*>(data.data()),
                         packet->payload.data())) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(channel_mutex_);
            if (sequence <= remote_sequence_) {
                return;
            }
            remote_sequence_ = sequence;
        }
        last_incoming_time_ = std::chrono::steady_clock::now();
        if (on_incoming_audio_ != nullptr) {
            on_incoming_audio_(std::move(packet));
        }
    });

    if (auto connected = udp->Connect(udp_server_, udp_port_); !connected) {
        ESP_LOGE(TAG, "Failed to connect UDP audio channel: %s",
                 connected.error().ToString().c_str());
        return ProtocolFail(ProtocolErrorFromNetwork(connected.error().code),
                            connected.error().ToString());
    }
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        if (channel_generation_ != generation) {
            return ProtocolFail(ProtocolError::kInvalidState, "stale udp channel");
        }
        udp_ = std::move(udp);
    }

    if (probe != nullptr) {
        if (probe_timer_ == nullptr) {
            const esp_timer_create_args_t args = {
                .callback = [](void*) { Application::GetInstance().NotifyProtocolPending(); },
                .name = "udp_probe",
            };
            if (esp_timer_create(&args, &probe_timer_) != ESP_OK) {
                return ProtocolFail(ProtocolError::kOutOfMemory, "udp_probe timer create failed");
            }
        }
        ProcessPending();
        if (error_occurred_) {
            return ProtocolFail(ProtocolError::kProtocolError, "udp probe failed");
        }
    }
    return ProtocolOk();
}

void MqttProtocol::ParseServerHello(const cJSON* root) {
    if (open_handle_ == kInvalidOperation) {
        awaiting_hello_.store(false, std::memory_order_release);
        return;
    }
    if (!awaiting_hello_.exchange(false) || root == nullptr) {
        return;
    }
    auto fail = [this](const char* reason, const char* detail) {
        ESP_LOGE(TAG, "%s: %s", reason, detail);
        SetError(Lang::Strings::SERVER_ERROR, detail);
        FinishOpen(ProtocolFail(ProtocolError::kProtocolError, reason, detail));
    };

    auto features = cJSON_GetObjectItem(root, "features");
    auto capability = cJSON_GetObjectItem(features, "udp_probe");
    if ((features != nullptr && !cJSON_IsObject(features)) ||
        (capability != nullptr && !cJSON_IsBool(capability))) {
        fail("invalid udp_probe capability", "invalid udp_probe capability");
        return;
    }
    const bool enable_probe = cJSON_IsTrue(capability);
    auto transport = cJSON_GetObjectItem(root, "transport");
    if (!cJSON_IsString(transport) || strcmp(transport->valuestring, "udp") != 0) {
        fail("unsupported transport", "unsupported transport");
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    if (cJSON_IsString(session_id)) {
        session_id_ = session_id->valuestring;
        ESP_LOGI(TAG, "Session ID: %s", session_id_.c_str());
    }

    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (cJSON_IsNumber(sample_rate)) {
            server_sample_rate_ = sample_rate->valueint;
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (cJSON_IsNumber(frame_duration)) {
            server_frame_duration_ = frame_duration->valueint;
        }
    }

    auto udp = cJSON_GetObjectItem(root, "udp");
    if (!cJSON_IsObject(udp)) {
        fail("UDP is not specified", "udp parameters missing");
        return;
    }
    auto server = cJSON_GetObjectItem(udp, "server");
    auto port = cJSON_GetObjectItem(udp, "port");
    auto key_item = cJSON_GetObjectItem(udp, "key");
    auto nonce_item = cJSON_GetObjectItem(udp, "nonce");
    if (!cJSON_IsString(server) || !cJSON_IsNumber(port) || port->valueint <= 0 ||
        port->valueint > UINT16_MAX || !cJSON_IsString(key_item) ||
        !cJSON_IsString(nonce_item)) {
        fail("invalid UDP parameters", "invalid UDP server/port/key/nonce");
        return;
    }

    std::string aes_nonce;
    std::string aes_key;
    if (!DecodeHexString(nonce_item->valuestring, aes_nonce) ||
        !DecodeHexString(key_item->valuestring, aes_key) || aes_nonce.size() != 16 ||
        aes_key.size() != 16) {
        fail("invalid AES key or nonce length", "invalid AES key or nonce length");
        return;
    }

    std::shared_ptr<ProbeChannel> probe;
    psa_status_t status = psa_crypto_init();
    if (status != PSA_SUCCESS) {
        fail("psa_crypto_init failed", "psa crypto init failed");
        return;
    }

    if (enable_probe) {
        probe = std::make_shared<ProbeChannel>(
            reinterpret_cast<const uint8_t*>(aes_nonce.data() + 4));
        psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
        psa_set_key_bits(&attributes, 128);
        psa_set_key_usage_flags(&attributes,
                                PSA_KEY_USAGE_SIGN_MESSAGE | PSA_KEY_USAGE_VERIFY_MESSAGE);
        psa_set_key_algorithm(&attributes,
                              PSA_ALG_TRUNCATED_MAC(PSA_ALG_HMAC(PSA_ALG_SHA_256), 16));
        status = psa_import_key(&attributes, reinterpret_cast<const uint8_t*>(aes_key.data()),
                                aes_key.size(), &probe->key);
        psa_reset_key_attributes(&attributes);
        if (status != PSA_SUCCESS) {
            fail("failed to import UDP HMAC key", "udp hmac key import failed");
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lock(crypto_mutex_);
        if (aes_key_id_ != PSA_KEY_ID_NULL) {
            psa_destroy_key(aes_key_id_);
            aes_key_id_ = PSA_KEY_ID_NULL;
        }
        psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
        psa_set_key_algorithm(&attributes, PSA_ALG_CTR);
        psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
        psa_set_key_bits(&attributes, 128);
        status = psa_import_key(&attributes, reinterpret_cast<const uint8_t*>(aes_key.data()),
                                aes_key.size(), &aes_key_id_);
        psa_reset_key_attributes(&attributes);
    }
    if (status != PSA_SUCCESS) {
        fail("failed to import AES key", "aes key import failed");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        probe_channel_ = std::move(probe);
        udp_server_ = server->valuestring;
        udp_port_ = port->valueint;
        aes_nonce_ = std::move(aes_nonce);
        local_sequence_ = 0;
        remote_sequence_ = 0;
    }
    hello_valid_ = true;

    auto result = SetupUdpChannel();
    if (!result.ok) {
        SetError(Lang::Strings::SERVER_ERROR, result.detail);
    }
    FinishOpen(result.ok ? ProtocolOk()
                         : ProtocolFail(result.error, result.message, result.detail));
    if (result.ok && on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }
}

bool MqttProtocol::CryptAesCtr(const uint8_t* input, size_t input_size, const uint8_t* nonce,
                               uint8_t* output) {
    std::lock_guard<std::mutex> lock(crypto_mutex_);
    if (aes_key_id_ == PSA_KEY_ID_NULL || input == nullptr || nonce == nullptr ||
        output == nullptr) {
        return false;
    }

    psa_cipher_operation_t operation = PSA_CIPHER_OPERATION_INIT;
    psa_status_t status = psa_cipher_encrypt_setup(&operation, aes_key_id_, PSA_ALG_CTR);
    if (status == PSA_SUCCESS) {
        status = psa_cipher_set_iv(&operation, nonce, 16);
    }
    size_t output_len = 0;
    if (status == PSA_SUCCESS) {
        status = psa_cipher_update(&operation, input, input_size, output, input_size, &output_len);
    }
    uint8_t finish_output[16];
    size_t finish_len = 0;
    if (status == PSA_SUCCESS) {
        status = psa_cipher_finish(&operation, finish_output, sizeof(finish_output), &finish_len);
    }
    psa_cipher_abort(&operation);
    if (status != PSA_SUCCESS || output_len != input_size || finish_len != 0) {
        ESP_LOGE(TAG, "AES-CTR operation failed, status: %ld", static_cast<long>(status));
        return false;
    }
    return true;
}

bool MqttProtocol::DecodeHexString(const std::string& hex_string, std::string& decoded) {
    decoded.clear();
    if ((hex_string.size() % 2) != 0) {
        return false;
    }
    decoded.reserve(hex_string.size() / 2);
    for (size_t i = 0; i < hex_string.size(); i += 2) {
        int high = CharToHex(hex_string[i]);
        int low = CharToHex(hex_string[i + 1]);
        if (high < 0 || low < 0) {
            decoded.clear();
            return false;
        }
        decoded.push_back(static_cast<char>((high << 4) | low));
    }
    return true;
}

bool MqttProtocol::IsAudioChannelOpened() const {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    return udp_ != nullptr && !error_occurred_ && !IsTimeout() &&
           (probe_channel_ == nullptr || !probe_channel_->probe.Failed());
}

void MqttProtocol::ReceivePong(const std::shared_ptr<ProbeChannel>& channel,
                               const std::string& data) {
    if (channel == nullptr || data.size() != 32) {
        return;
    }
    int64_t elapsed_us;
    unsigned attempts;
    {
        channel->receiving_pong = true;
        const int64_t now = esp_timer_get_time();
        struct Reception {
            std::atomic<bool>& active;
            ~Reception() { active = false; }
        } reception{channel->receiving_pong};
        std::lock_guard<std::mutex> lock(channel_mutex_);
        if (probe_channel_ != channel ||
            !channel->probe.Matches(reinterpret_cast<const uint8_t*>(data.data()), now)) {
            return;
        }
        const auto algorithm = PSA_ALG_TRUNCATED_MAC(PSA_ALG_HMAC(PSA_ALG_SHA_256), 16);
        if (psa_mac_verify(channel->key, algorithm, reinterpret_cast<const uint8_t*>(data.data()),
                           16, reinterpret_cast<const uint8_t*>(data.data() + 16), 16) !=
            PSA_SUCCESS) {
            return;
        }
        elapsed_us = channel->probe.ElapsedUs(now);
        attempts = channel->probe.Attempts();
        channel->probe.Complete(now, esp_random() % (UdpProbe::kIntervalUs / 10 + 1));
        ArmProbeTimer(channel->probe.NextActionAt());
    }
    if (attempts == 1) {
        ESP_LOGI(TAG, "UDP RTT: %lld.%03lld ms", static_cast<long long>(elapsed_us / 1000),
                 static_cast<long long>(elapsed_us % 1000));
    }
}

void MqttProtocol::ArmProbeTimer(int64_t due) {
    if (probe_timer_ == nullptr) {
        return;
    }
    esp_timer_stop(probe_timer_);
    esp_timer_start_once(probe_timer_, std::max<int64_t>(1, due - esp_timer_get_time()));
}

void MqttProtocol::ProcessPending() {
    std::shared_ptr<Udp> udp;
    std::string packet;
    bool failed = false;
    bool crypto_error = false;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        const auto channel = probe_channel_;
        if (channel == nullptr || udp_ == nullptr) {
            return;
        }
        const auto now = esp_timer_get_time();
        if (channel->receiving_pong.load()) {
            ArmProbeTimer(now + 10000);
            return;
        }
        auto action = channel->probe.Poll(now);
        failed = action == UdpProbe::Action::Failed;
        if (action == UdpProbe::Action::Send) {
            auto& bytes = channel->probe.Packet();
            size_t length = 0;
            const auto algorithm = PSA_ALG_TRUNCATED_MAC(PSA_ALG_HMAC(PSA_ALG_SHA_256), 16);
            if (psa_mac_compute(channel->key, algorithm, bytes.data(), 16, bytes.data() + 16, 16,
                                &length) != PSA_SUCCESS ||
                length != 16) {
                failed = true;
                crypto_error = true;
            } else {
                udp = udp_;
                packet.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            }
        }
        if (failed) {
            esp_timer_stop(probe_timer_);
        } else {
            ArmProbeTimer(channel->probe.NextActionAt());
        }
    }
    if (failed) {
        if (open_handle_ != kInvalidOperation) {
            FinishOpen(ProtocolFail(ProtocolError::kTimeout, "udp probe timeout"));
        }
        SetError(crypto_error ? Lang::Strings::SERVER_ERROR : Lang::Strings::SERVER_TIMEOUT,
                 crypto_error ? "udp_probe_auth_error" : "udp_probe_timeout");
        CloseAudioChannel();
    } else if (udp != nullptr) {
        udp->Send(packet);
    }
}
