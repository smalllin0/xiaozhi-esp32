#include "wifi_board.h"

#include "display.h"
#include "application.h"
#include "my_wifi.h"
#include "net/wifi_network.h"
#include "system_info.h"
#include "assets/lang_config.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_wifi.h>

#include <cstdio>

#include <material_symbols.h>

static const char *TAG = "WifiBoard";

// Connection timeout in seconds
static constexpr int CONNECT_TIMEOUT_SEC = 60;
// MyWifi 没有断开回调，轮询合成事件
static constexpr int STATE_POLL_INTERVAL_US = 1000 * 1000;
// 配网页地址：MyWifi 固定 AP 网关 192.168.4.1
static constexpr const char* kPortalUrl = "http://192.168.4.1/";

namespace {
/// @brief 与 MyWifi::SetApSsid 相同的生成规则：前缀 + SoftAP MAC 后两字节
std::string MakeApSsid(const char* prefix) {
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) {
        return std::string(prefix);
    }
    char ssid[32] = {};
    snprintf(ssid, sizeof(ssid), "%s-%02X%02X", prefix, mac[4], mac[5]);
    return ssid;
}
}  // namespace

WifiBoard::WifiBoard() {
    ap_ssid_ = MakeApSsid("Xiaozhi");

    esp_timer_create_args_t timer_args = {
        .callback = OnWifiConnectTimeout,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_connect_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&timer_args, &connect_timer_);

    esp_timer_create_args_t poll_args = {
        .callback = OnStatePoll,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_state_poll",
        .skip_unhandled_events = true
    };
    if (esp_timer_create(&poll_args, &state_timer_) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create WiFi state poll timer");
    }
}

WifiBoard::~WifiBoard() {
    if (connect_timer_) {
        esp_timer_stop(connect_timer_);
        esp_timer_delete(connect_timer_);
    }
    if (state_timer_) {
        esp_timer_stop(state_timer_);
        esp_timer_delete(state_timer_);
    }
}

std::string WifiBoard::GetBoardType() {
    return "wifi";
}

void WifiBoard::StartNetwork() {
    auto& wifi = MyWifi::GetInstance();
    wifi.SetApSsid("Xiaozhi");
    wifi.OnScanBegin([this]() { OnNetworkEvent(NetworkEvent::Scanning); });
    wifi.OnConnect([this](const std::string& ssid) {
        OnNetworkEvent(NetworkEvent::Connecting, ssid);
    });
    wifi.OnConnected([this](const std::string& ssid) {
        OnNetworkEvent(NetworkEvent::Connected, ssid);
    });

    // 协议栈 / STA / 扫描定时器都在 Start() 里起来；之后由 MyWifi 自己
    // 按保存的凭据扫描、连接、断线重试。
    wifi.Start();

    if (state_timer_ != nullptr) {
        esp_timer_start_periodic(state_timer_, STATE_POLL_INTERVAL_US);
    }

    TryWifiConnect();
}

void WifiBoard::TryWifiConnect() {
    auto& wifi = MyWifi::GetInstance();
    if (wifi.GetSaveAuthCount() == 0) {
        // No SSID configured, enter config mode
        // Wait for the board version to be shown
        vTaskDelay(pdMS_TO_TICKS(1500));
        StartWifiConfigMode();
        return;
    }

    ESP_LOGI(TAG, "Starting WiFi connection attempt");
    esp_timer_start_once(connect_timer_, CONNECT_TIMEOUT_SEC * 1000000ULL);
}

void WifiBoard::OnNetworkEvent(NetworkEvent event, const std::string& data) {
    switch (event) {
        case NetworkEvent::Connected:
            esp_timer_stop(connect_timer_);
            in_config_mode_ = false;
            ESP_LOGI(TAG, "Connected to WiFi: %s", data.c_str());
            break;
        case NetworkEvent::Scanning:
            ESP_LOGD(TAG, "WiFi scanning");
            break;
        case NetworkEvent::Connecting:
            ESP_LOGI(TAG, "WiFi connecting to %s", data.c_str());
            break;
        case NetworkEvent::Disconnected:
            ESP_LOGW(TAG, "WiFi disconnected");
            break;
        case NetworkEvent::WifiConfigModeEnter:
            ESP_LOGI(TAG, "WiFi config mode entered");
            in_config_mode_ = true;
            break;
        case NetworkEvent::WifiConfigModeExit:
            ESP_LOGI(TAG, "WiFi config mode exited");
            in_config_mode_ = false;
            TryWifiConnect();
            break;
        default:
            break;
    }

    if (network_event_callback_) {
        network_event_callback_(event, data);
    }
}

void WifiBoard::SetNetworkEventCallback(NetworkEventCallback callback) {
    network_event_callback_ = std::move(callback);
}

void WifiBoard::OnStatePoll(void* arg) {
    auto* board = static_cast<WifiBoard*>(arg);
    auto& wifi = MyWifi::GetInstance();
    const bool connected = wifi.IsConnected();
    if (connected == board->connected_reported_) {
        return;
    }

    board->connected_reported_ = connected;
    if (connected) {
        board->OnNetworkEvent(NetworkEvent::Connected, wifi.GetSsid());
    } else {
        board->OnNetworkEvent(NetworkEvent::Disconnected);
    }
}

void WifiBoard::OnWifiConnectTimeout(void* arg) {
    auto* board = static_cast<WifiBoard*>(arg);
    if (board->connected_reported_) {
        return;
    }
    ESP_LOGW(TAG, "WiFi connection timeout, entering config mode");
    board->StartWifiConfigMode();
}

void WifiBoard::StartWifiConfigMode() {
    if (in_config_mode_ && portal_started_) {
        return;
    }
    in_config_mode_ = true;
    // Transition to wifi configuring state
    Application::GetInstance().SetDeviceState(kDeviceStateWifiConfiguring);

    if (!portal_started_) {
        portal_started_ = true;
        if (xTaskCreate(PortalTask, "wifi_portal", 4096, this, 3, nullptr) != pdPASS) {
            ESP_LOGE(TAG, "Failed to start WiFi config portal task");
            portal_started_ = false;
            return;
        }
    }

    // Show config prompt after a short delay
    Application::GetInstance().Schedule([board = this]() {
        std::string hint = Lang::Strings::CONNECT_TO_HOTSPOT;
        hint += board->ap_ssid_;
        hint += Lang::Strings::ACCESS_VIA_BROWSER;
        hint += kPortalUrl;

        Application::GetInstance().Alert(Lang::Strings::WIFI_CONFIG_MODE, hint.c_str(), "gear",
                                        Lang::Sounds::OGG_WIFICONFIG);
    });
}

void WifiBoard::PortalTask(void* arg) {
    (void)arg;
    ESP_LOGI(TAG, "Starting WiFi config portal");
    // 常驻循环：AP + DHCP(option 6/114) + 本地 DNS 劫持 + 配置页
    MyWifi::GetInstance().EnterConfigMode();
    vTaskDelete(nullptr);
}

void WifiBoard::EnterWifiConfigMode() {
    ESP_LOGI(TAG, "EnterWifiConfigMode called");
    GetDisplay()->ShowNotification(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);

    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();

    if (state == kDeviceStateSpeaking || state == kDeviceStateNotifying ||
        state == kDeviceStateListening || state == kDeviceStateIdle) {
        // Reset protocol (close audio channel, reset protocol)
        Application::GetInstance().ResetProtocol();

        Application::GetInstance().Schedule([board = this]() {
            // Wait for 1 second to allow speaking to finish gracefully
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_timer_stop(board->connect_timer_);
            board->StartWifiConfigMode();
        });
        return;
    }

    if (state != kDeviceStateStarting) {
        ESP_LOGE(TAG, "EnterWifiConfigMode called but device state is not starting or speaking, device state: %d", state);
        return;
    }

    esp_timer_stop(connect_timer_);
    StartWifiConfigMode();
}

bool WifiBoard::IsInWifiConfigMode() const {
    return in_config_mode_;
}

NetworkInterface* WifiBoard::GetNetwork() {
    return &WifiNetwork::GetInstance();
}

const char* WifiBoard::GetNetworkStateIcon() {
    auto& wifi = MyWifi::GetInstance();

    if (in_config_mode_) {
        return MATERIAL_SYMBOLS_WIFI;
    }
    if (!wifi.IsConnected()) {
        return MATERIAL_SYMBOLS_WIFI_OFF;
    }

    int rssi = wifi.GetRssi();
    if (rssi >= -65) {
        return MATERIAL_SYMBOLS_WIFI;
    } else if (rssi >= -75) {
        return MATERIAL_SYMBOLS_WIFI_2_BAR;
    }
    return MATERIAL_SYMBOLS_WIFI_1_BAR;
}

std::string WifiBoard::GetBoardJson() {
    auto& wifi = MyWifi::GetInstance();
    std::string json = R"({"type":")" + std::string(BOARD_TYPE) + R"(",)";
    json += R"("name":")" + std::string(BOARD_NAME) + R"(",)";
    json += R"("manufacturer":")" + std::string(BOARD_MANUFACTURER) + R"(",)";

    if (!in_config_mode_) {
        json += R"("ssid":")" + wifi.GetSsid() + R"(",)";
        json += R"("rssi":)" + std::to_string(wifi.GetRssi()) + R"(,)";
        json += R"("channel":)" + std::to_string(wifi.GetChannel()) + R"(,)";
        json += R"("ip":")" + wifi.GetIpAddress() + R"(",)";
    }

    json += R"("mac":")" + SystemInfo::GetMacAddress() + R"("})";
    return json;
}

void WifiBoard::SetPowerSaveLevel(PowerSaveLevel level) {
    // my-wifi 只暴露开/关两档：低功耗开 modem sleep，其余保持全速
    MyWifi::GetInstance().SetPowerSaveMode(level == PowerSaveLevel::LOW_POWER);
}

std::string WifiBoard::GetDeviceStatusJson() {
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    if (auto codec = board.GetAudioCodec()) {
        cJSON_AddNumberToObject(audio_speaker, "volume", codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen
    auto screen = cJSON_CreateObject();
    if (auto backlight = board.GetBacklight()) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    if (auto display = board.GetDisplay(); display && display->height() > 64) {
        if (auto theme = display->GetTheme()) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int level = 0;
    bool charging = false, discharging = false;
    if (board.GetBatteryLevel(level, charging, discharging)) {
        auto battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto& wifi = MyWifi::GetInstance();
    auto network = cJSON_CreateObject();
    cJSON_AddStringToObject(network, "type", "wifi");
    cJSON_AddStringToObject(network, "ssid", wifi.GetSsid().c_str());
    int rssi = wifi.GetRssi();
    const char* signal = rssi >= -60 ? "strong" : (rssi >= -70 ? "medium" : "weak");
    cJSON_AddStringToObject(network, "signal", signal);
    cJSON_AddItemToObject(root, "network", network);

    // Chip temperature
    float temp = 0.0f;
    if (board.GetTemperature(temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    AddSystemStatus(root);

    auto str = cJSON_PrintUnformatted(root);
    std::string result(str);
    cJSON_free(str);
    cJSON_Delete(root);
    return result;
}
