#include "wifi_board.h"
#include "codecs/es8311_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "i2c_device.h"

#include <esp_log.h>
#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include "led/single_led.h"
#include "assets/lang_config.h"
#include "esp_lcd_panel_gc9301.h"

#include "power_save_timer.h"
#include "power_manager.h"
#include "power_controller.h"
#include "gpio_manager.h"
#include "sd_card.h"
#include "sd_audio_player.h"
#include "sd_music_index.h"
#include "mcp_server.h"
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_random.h>
#include <sys/stat.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#define BOARD_TAG "JiuchuanDevBoard"
#define __USER_GPIO_PWRDOWN__

namespace {

// 一次最多排这么多首，避免模型把整个卡都塞进队列。
// 一类歌通常几十首，放到 200 才能满足"这一类放完"
constexpr size_t kMaxQueueFiles = 200;

bool IsDirectoryPath(const std::string& path) {
    struct stat st = {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool HasAudioExtension(const std::string& name) {
    static const char* kExts[] = {".mp3", ".wav", ".flac", ".aac", ".m4a", ".ogg",
                                  ".opus", ".ts", ".amr", ".pcm", ".adpcm"};
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) {
        return false;
    }
    std::string ext = name.substr(dot);
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    for (const char* e : kExts) {
        if (ext == e) {
            return true;
        }
    }
    return false;
}

void ShuffleFiles(std::vector<std::string>& files) {
    for (size_t i = files.size(); i > 1; --i) {
        const size_t j = static_cast<size_t>(esp_random()) % i;
        std::swap(files[i - 1], files[j]);
    }
}

/// @brief 收集目录下的音频文件（只扫一层，跳过子目录）
void CollectAudioFiles(SdCard& card, const std::string& dir, std::vector<std::string>& out) {
    size_t index = 0;
    while (out.size() < kMaxQueueFiles) {
        std::string json;
        size_t      count = 0;
        const bool  more  = card.ListDir(dir, json, 4096, count, index);
        if (count == 0) {
            break;
        }

        CJsonUniquePtr entries(cJSON_Parse(json.c_str()));
        cJSON*          item = nullptr;
        cJSON_ArrayForEach(item, entries.get()) {
            if (!cJSON_IsString(item) || item->valuestring == nullptr) {
                continue;
            }
            const std::string name = item->valuestring;
            // 目录在 ListDir 里以 '/' 结尾
            if (name.empty() || name.back() == '/' || !HasAudioExtension(name)) {
                continue;
            }
            out.push_back(dir + "/" + name);
            if (out.size() >= kMaxQueueFiles) {
                break;
            }
        }

        index += count;
        if (!more) {
            break;
        }
    }
}

/// @brief 名字模糊匹配最多回几个候选给模型
constexpr size_t kMaxCandidates = 6;

std::string ToLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

/// @brief 取文件名主干："/儿歌/小星星.mp3" -> "小星星"
std::string FileStem(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    std::string  name  = (slash == std::string::npos) ? path : path.substr(slash + 1);
    const size_t dot   = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        name = name.substr(0, dot);
    }
    return name;
}

/// @brief 在整张卡里按名字找歌，结果按匹配度降序
/// @note 走开机建好的索引，不再每次遍历整卡；索引没就绪时 Ensure() 会补扫一次
void SearchAudioFiles(SdCard& card, const std::string& keyword, std::vector<std::string>& out,
                      size_t limit = kMaxCandidates) {
    const std::string kw = ToLowerAscii(FileStem(keyword));
    if (kw.empty()) {
        return;
    }
    auto& index = SdMusicIndex::GetInstance();
    index.Ensure(card);
    for (const auto& path : index.Search(kw, limit)) {
        out.push_back(path.empty() ? path : card.FullPath(path));
    }
}

/// @brief 把绝对路径收敛成相对挂载点的形式（"/sdcard/儿歌/a.mp3" -> "/儿歌/a.mp3"）
std::string ToRelative(const std::string& path) {
    const std::string mount = SdCard::kMountPoint;
    if (path.compare(0, mount.size(), mount) != 0) {
        return path;
    }
    std::string rel = path.substr(mount.size());
    return rel.empty() ? "/" : rel;
}

std::string TrimSpace(const std::string& s) {
    const size_t begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return "";
    }
    const size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(begin, end - begin + 1);
}

}  // namespace

// 自定义LCD显示器类，用于圆形屏幕适配
class CustomLcdDisplay : public SpiLcdDisplay
{
public:
    CustomLcdDisplay(esp_lcd_panel_io_handle_t io_handle,
                     esp_lcd_panel_handle_t panel_handle,
                     int width,
                     int height,
                     int offset_x,
                     int offset_y,
                     bool mirror_x,
                     bool mirror_y,
                     bool swap_xy)
        : SpiLcdDisplay(io_handle, panel_handle, width, height, offset_x, offset_y, mirror_x, mirror_y, swap_xy)
    {
    }
    virtual void SetupUI() override {
        SpiLcdDisplay::SetupUI();
        DisplayLockGuard lock(this);
        // 状态栏容器适配
        lv_obj_set_style_pad_left(top_bar_, LV_HOR_RES * 0.12, 0);  // 左侧填充12%
        lv_obj_set_style_pad_right(top_bar_, LV_HOR_RES * 0.12, 0); // 右侧填充12%
        // 表情容器上移适配
        lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, -30);          // 向上偏移30
        // 消息栏适配
        lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, -20);     // 向上偏移20
    }
};

class JiuchuanDevBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t codec_i2c_bus_;
    Button boot_button_;
    Button pwr_button_;
    Button wifi_button;
    Button cmd_button;
    LcdDisplay*     display_;
    PowerSaveTimer* power_save_timer_;
    PowerManager*   power_manager_;
    esp_lcd_panel_io_handle_t   panel_io = NULL;
    esp_lcd_panel_handle_t      panel = NULL;
    SdCard                      sd_card_;
    SdAudioPlayer               sd_audio_;

    // 音量映射函数：将内部音量(0-80)映射为显示音量(0-100%)
    int MapVolumeForDisplay(int internal_volume) {
        // 确保输入在有效范围内
        if (internal_volume < 0) internal_volume = 0;
        if (internal_volume > 80) internal_volume = 80;
        
        // 将0-80映射到0-100
        // 公式: 显示音量 = (内部音量 / 80) * 100
        return (internal_volume * 100) / 80;
    }
    
    void InitializePowerManager() {
        power_manager_ = new PowerManager(PWR_ADC_GPIO);
        power_manager_->OnChargingStatusChanged([this](bool is_charging) {
            if (is_charging) {
                power_save_timer_->SetEnabled(false);
            } else {
                power_save_timer_->SetEnabled(true);
            }
        });
    }

    void InitializePowerSaveTimer() {
        #ifndef __USER_GPIO_PWRDOWN__
        RTC_DATA_ATTR static bool long_press_occurred = false;
        esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
        if (cause == ESP_SLEEP_WAKEUP_EXT0) {
            ESP_LOGI(BOARD_TAG, "Wake up by EXT0");
            const int64_t start = esp_timer_get_time();
            ESP_LOGI(BOARD_TAG, "esp_sleep_get_wakeup_cause");
            while (gpio_get_level(PWR_BUTTON_GPIO) == 0) {
                if (esp_timer_get_time() - start > 3000000) {
                    long_press_occurred = true;
                    break;
                }
                vTaskDelay(100 / portTICK_PERIOD_MS);
            }
            
            if (long_press_occurred) {
                ESP_LOGI(BOARD_TAG, "Long press wakeup");
                long_press_occurred = false;
            } else {
                ESP_LOGI(BOARD_TAG, "Short press, return to sleep");
                ESP_ERROR_CHECK(esp_sleep_enable_ext0_wakeup(PWR_BUTTON_GPIO, 0));
                ESP_ERROR_CHECK(rtc_gpio_pullup_en(PWR_BUTTON_GPIO));  // 内部上拉
                ESP_ERROR_CHECK(rtc_gpio_pulldown_dis(PWR_BUTTON_GPIO));
                esp_deep_sleep_start();
            }
        }
        #endif
        //一分钟进入浅睡眠，5分钟进入深睡眠关机
        power_save_timer_ = new PowerSaveTimer(-1, (60*5), -1);
        // power_save_timer_ = new PowerSaveTimer(-1, 6, 10);//test
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(1);
        });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness();
        });
        power_save_timer_->OnShutdownRequest([this]() {
            ESP_LOGI(BOARD_TAG, "Shutting down");
            #ifndef __USER_GPIO_PWRDOWN__
            ESP_ERROR_CHECK(esp_sleep_enable_ext0_wakeup(PWR_BUTTON_GPIO, 0));
            ESP_ERROR_CHECK(rtc_gpio_pullup_en(PWR_BUTTON_GPIO));  // 内部上拉
            ESP_ERROR_CHECK(rtc_gpio_pulldown_dis(PWR_BUTTON_GPIO));

            esp_lcd_panel_disp_on_off(panel, false); //关闭显示
            esp_deep_sleep_start();
            #else
            rtc_gpio_set_level(PWR_EN_GPIO, 0);
            rtc_gpio_hold_dis(PWR_EN_GPIO);
            #endif
        });
        power_save_timer_->SetEnabled(true);
    }

    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &codec_i2c_bus_));

    }

    void InitializeButtons() {
        static bool pwrbutton_unreleased = false;

        if (gpio_get_level(GPIO_NUM_3) == 1) {
            pwrbutton_unreleased = true;
        }
        // 配置GPIO
        ESP_LOGI(BOARD_TAG, "Configuring power button GPIO");
        GpioManager::Config(GPIO_NUM_3, GpioManager::GpioMode::INPUT_PULLDOWN);

        boot_button_.OnClick([this]() {
            ESP_LOGI(BOARD_TAG, "Boot button clicked");
            power_save_timer_->WakeUp();
        });

        // 检查电源按钮初始状态
        ESP_LOGI(BOARD_TAG, "Power button initial state: %d", GpioManager::GetLevel(PWR_BUTTON_GPIO));

        // 高电平有效长按关机逻辑
        pwr_button_.OnPressDown([this]() {
            pwrbutton_unreleased = false;
        });
        pwr_button_.OnLongPress([this]()
                                {
        ESP_LOGI(BOARD_TAG, "Power button long press detected (high-active)");

            if (pwrbutton_unreleased){
                ESP_LOGI(BOARD_TAG, "开机后电源键未松开,取消关机");
                return;
            }
            
            // 高电平有效防抖确认
            for (int i = 0; i < 5; i++) {
                int level = GpioManager::GetLevel(PWR_BUTTON_GPIO);
                ESP_LOGD(BOARD_TAG, "Debounce check %d: GPIO%d level=%d", i+1, PWR_BUTTON_GPIO, level);
                
                if (level == 0) {
                    ESP_LOGW(BOARD_TAG, "Power button inactive during confirmation - abort shutdown");
                    return;
                }
                vTaskDelay(100 / portTICK_PERIOD_MS);
            }
            
            ESP_LOGI(BOARD_TAG, "Confirmed power button pressed - initiating shutdown");
            power_manager_->SetPowerState(PowerState::SHUTDOWN); });

        //单击切换状态
        pwr_button_.OnClick([this]()
                            {
            // 获取当前应用实例和状态
            auto &app = Application::GetInstance();
            auto current_state = app.GetDeviceState();

            ESP_LOGI(BOARD_TAG, "当前设备状态: %d", current_state);

            // 用户主动打断：让本地音乐立刻让路，并解除"拦截服务器 TTS"的判定。
            // 只靠 SetWakeWordTap 覆盖不到按键路径，不置这一位的话这一轮回复会被
            // PlaybackHook 当成"服务器插话"abort 掉。
            sd_audio_.SetDucked(true);

            if (current_state == kDeviceStateIdle) {
                // 如果当前是待命状态，切换到聆听状态
                ESP_LOGI(BOARD_TAG, "从待命状态切换到聆听状态");
                app.ToggleChatState(); // 切换到聆听状态
            } else if (current_state == kDeviceStateListening) {
                // 如果当前是聆听状态，切换到待命状态
                ESP_LOGI(BOARD_TAG, "从聆听状态切换到待命状态");
                app.ToggleChatState(); // 切换到待命状态
            } else if (current_state == kDeviceStateSpeaking ||
                       current_state == kDeviceStateNotifying) {
                // 如果当前是说话状态，终止说话并切换到待命状态
                ESP_LOGI(BOARD_TAG, "从说话状态切换到待命状态");
                app.ToggleChatState(); // 终止说话
            } else {
                // 其他状态下只唤醒设备
                ESP_LOGI(BOARD_TAG, "唤醒设备");
                power_save_timer_->WakeUp();
            } });

        // 电源键三击：重置WiFi
        pwr_button_.OnMultipleClick([this]() {
            ESP_LOGI(BOARD_TAG, "Power button triple click: 重置WiFi");
            power_save_timer_->WakeUp();
            EnterWifiConfigMode();
        }, 3);

        wifi_button.OnPressDown([this]()
                            {
           ESP_LOGI(BOARD_TAG, "Volume up button pressed");
            power_save_timer_->WakeUp();

            auto codec = GetAudioCodec();
            int current_vol = codec->output_volume(); // 获取实际当前音量
            current_vol = (current_vol + 8 > 80) ? 80 : current_vol + 8;
            
            codec->SetOutputVolume(current_vol);

            ESP_LOGI(BOARD_TAG, "Current volume: %d", current_vol);
            int display_volume = MapVolumeForDisplay(current_vol);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(display_volume) + "%");});

        cmd_button.OnPressDown([this]()
                           {
           ESP_LOGI(BOARD_TAG, "Volume down button pressed");
            power_save_timer_->WakeUp();

            auto codec = GetAudioCodec();
            int current_vol = codec->output_volume(); // 获取实际当前音量
            current_vol = (current_vol - 8 < 0) ? 0 : current_vol - 8;
            
            codec->SetOutputVolume(current_vol);

            ESP_LOGI(BOARD_TAG, "Current volume: %d", current_vol);
            if (current_vol == 0) {
                GetDisplay()->ShowNotification(Lang::Strings::MUTED);
            } else {
                int display_volume = MapVolumeForDisplay(current_vol);
                GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(display_volume) + "%");
            }});
    }

    void InitializeGC9301isplay()
    {
        // 液晶屏控制IO初始化
        ESP_LOGI(BOARD_TAG, "test Install panel IO");
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SPI_MOSI_PIN;
        buscfg.sclk_io_num = DISPLAY_SPI_SCK_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));

        // 初始化SPI总线
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_SPI_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 3;
        io_config.pclk_hz = 80 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io);

        // 初始化液晶屏驱动芯片9309
        ESP_LOGI(BOARD_TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR;
        panel_config.bits_per_pixel = 16;
        esp_lcd_new_panel_gc9309na(panel_io, &panel_config, &panel);

        esp_lcd_panel_reset(panel);

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, false);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        display_ = new CustomLcdDisplay(panel_io, panel,
                                        DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
}

    void InitializeSdCard()
    {
        // TF 卡是可选外设：没插卡时 Init() 返回 false，不影响开机
        if (!sd_card_.Init()) {
            ESP_LOGW(BOARD_TAG, "TF 卡未挂载，跳过 SD 相关功能");
        }
    }

    void InitializeSdAudio()
    {
        if (!sd_card_.IsMounted()) {
            ESP_LOGW(BOARD_TAG, "TF 卡未挂载，本地音频播放不可用");
            return;
        }

        AudioCodec* codec = GetAudioCodec();
        if (codec == nullptr || !sd_audio_.Init(codec, &sd_card_)) {
            ESP_LOGE(BOARD_TAG, "本地音频播放器初始化失败");
            return;
        }

        // 播放器直接写 codec，需要让 AudioService 知道输出还活着，
        // 否则 15 秒空闲后功耗定时器会把输出关掉，音乐会静音。
        sd_audio_.SetOutputActiveHook([]() {
            Application::GetInstance().GetAudioService().NotifyOutputActive();
        });

        auto& audio_service = Application::GetInstance().GetAudioService();
        audio_service.SetWakeWordTap([this]() {
            sd_audio_.SetDucked(true);
        });

        // 非空闲状态（连接/聆听/说话）都让本地播放让路
        sd_audio_.SetAiSpeakingHook([]() {
            return Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
        });

        // 云端在 tts.stop 之后会把设备切到 Listening（AutoStop 模式的默认行为），开播前必须主动退出聆听
        sd_audio_.SetListeningHook([]() {
            return Application::GetInstance().GetDeviceState() == kDeviceStateListening;
        });
        sd_audio_.SetLeaveListeningHook([]() {
            Application::GetInstance().StopListening();
        });
        // 区分"停在聆听态等用户开口"和"对话已结束但状态没退"：后者要主动退出聆听，
        // 否则 AutoStop 模式下设备会一直停在 Listening，音乐再也接不回来
        sd_audio_.SetVoiceDetectedHook([]() {
            return Application::GetInstance().GetAudioService().IsVoiceDetected();
        });

        // 播放期间服务器自发的插入话语（收尾语、"再见"）要拦掉
        Application::GetInstance().SetLocalPlaybackHook([this]() {
            const auto state = Application::GetInstance().GetDeviceState();
            return state == kDeviceStateIdle && sd_audio_.IsPlaying() && !sd_audio_.IsDucked();
        });

        // 开机扫一遍卡，按目录建好类别索引（后台低优先级任务，不阻塞启动）。
        // 工具读内存索引即可，不必每次遍历整卡。
        SdMusicIndex::GetInstance().StartScan(&sd_card_);
    }

    void InitializeBoardMcpTools() {
        auto& mcp_server = McpServer::GetInstance();

        // 注册查询 SD 工具
        {
            Property path_prop("path", kPropertyTypeString, std::string("/"));
            path_prop.SetMaxLength(96);

            PropertyList props;
            props.AddProperty(path_prop);
            props.AddProperty(Property("index", kPropertyTypeInteger, 0, 0, 65535));

            mcp_server.AddTool(
                "self.sdcard.list",
                "Look inside the device's TF card.\n"
                "ANSWER \"有哪些音乐\" WITH path=\"/\": the reply then also carries `categories` "
                "(name + path + songs) and a ready-to-read `say`. Read `say` out, stop, and let "
                "the user choose; when they name one, call self.sdcard.play with "
                "category=<name>.\n"
                "Other directories: `entries` are full paths relative to /sdcard (folders end "
                "with '/', ready to pass to self.sdcard.play).\n"
                "`path` is relative to the mount point, \"/\" is the root. If the reply has "
                "\"more\": true, call again with `index` = the returned \"next\".\n"
                "End the turn after answering: never say goodbye, never say you are leaving or "
                "resting, never ask whether the user needs anything else.",
                props, 
                [this](const PropertyList& properties) -> ToolResult {
                    if (!sd_card_.IsMounted()) {
                        return std::unexpected("TF card is not mounted");
                    }

                    const std::string path  = properties["path"].value<std::string>();
                    const int         index = properties["index"].value<int>();

                    if (!sd_card_.Exists(path)) {
                        return std::unexpected("No such directory on the TF card: " + path);
                    }

                    // 一次最多 4 KB
                    std::string entries_json;
                    size_t      count = 0;
                    const bool  more  = sd_card_.ListDir(path, entries_json, 4096, count, static_cast<size_t>(index));

                    CJsonUniquePtr result(cJSON_CreateObject());
                    if (result == nullptr) {
                        return std::unexpected("Out of memory");
                    }
                    cJSON_AddStringToObject(result.get(), "path", path.c_str());
                    cJSON_AddBoolToObject(result.get(), "more", more);
                    if (more) {
                        cJSON_AddNumberToObject(result.get(), "next",
                                                static_cast<double>(index) + static_cast<double>(count));
                    }

                    // ListDir 只给出裸文件名，模型拿去直接调 play 会解析到错误的目录。
                    // 这里补成相对挂载点的完整路径（"/music/a.mp3"），条目可直接回填给 play。
                    const std::string mount = SdCard::kMountPoint;
                    std::string       rel_dir = sd_card_.FullPath(path);
                    if (rel_dir.compare(0, mount.size(), mount) == 0) {
                        rel_dir.erase(0, mount.size());
                    }
                    while (!rel_dir.empty() && rel_dir.back() == '/') {
                        rel_dir.pop_back();
                    }

                    CJsonUniquePtr entries(cJSON_Parse(entries_json.c_str()));
                    if (entries != nullptr) {
                        cJSON* item = nullptr;
                        CJsonUniquePtr filtered(cJSON_CreateArray());
                        size_t         kept = 0;
                        cJSON_ArrayForEach(item, entries.get()) {
                            if (!cJSON_IsString(item) || item->valuestring == nullptr) {
                                continue;
                            }
                            const std::string name = item->valuestring;
                            // 索引文件是固件自己写的，别让模型看见
                            if (name == SdMusicIndex::kIndexName ||
                                name == SdMusicIndex::kRootIndexName) {
                                continue;
                            }
                            const std::string joined = rel_dir + "/" + name;
                            if (filtered != nullptr) {
                                cJSON_AddItemToArray(filtered.get(),
                                                     cJSON_CreateString(joined.c_str()));
                            }
                            ++kept;
                        }
                        cJSON_AddNumberToObject(result.get(), "count",
                                                static_cast<double>(kept));
                        if (filtered != nullptr) {
                            cJSON_AddItemToObject(result.get(), "entries", filtered.release());
                        }
                    }

                    // 根目录顺带把音乐类别报出来 —— 这是"有哪些音乐"的唯一入口，
                    // 类别名和问句都由固件拼好，模型不用自己念目录名（容易念错，
                    // 也容易把几十首歌名当类别念出来）。
                    if (rel_dir.empty() || rel_dir == "/") {
                        auto& index = SdMusicIndex::GetInstance();
                        index.Ensure(sd_card_);
                        const auto cats = index.List();

                        CJsonUniquePtr arr(cJSON_CreateArray());
                        std::string     say;
                        if (cats.empty()) {
                            say = "卡里还没有音乐文件。";
                        } else {
                            std::vector<std::string> labels;
                            const size_t shown = std::min<size_t>(cats.size(), 6);
                            for (size_t i = 0; i < cats.size(); ++i) {
                                cJSON* one = cJSON_CreateObject();
                                if (one != nullptr && arr != nullptr) {
                                    cJSON_AddStringToObject(one, "name", cats[i].name.c_str());
                                    cJSON_AddStringToObject(one, "path", cats[i].path.c_str());
                                    cJSON_AddNumberToObject(one, "songs",
                                                            static_cast<double>(cats[i].songs));
                                    cJSON_AddItemToArray(arr.get(), one);
                                }
                                if (i < shown) {
                                    labels.push_back(cats[i].name);
                                }
                            }
                            say = "卡里有";
                            for (size_t i = 0; i < labels.size(); ++i) {
                                if (i > 0) {
                                    say += "、";
                                }
                                say += labels[i];
                            }
                            if (cats.size() > shown) {
                                say += "等";
                            }
                            say += "，你想听哪一类？";
                        }
                        if (arr != nullptr) {
                            cJSON_AddItemToObject(result.get(), "categories", arr.release());
                        }
                        cJSON_AddStringToObject(result.get(), "say", say.c_str());
                    }
                    return result.release();
                });
        }
        
        // 注册播放 SD 卡上的音乐工具
        {
            Property play_path_prop("path", kPropertyTypeString, std::string(""));
            play_path_prop.SetMaxLength(160);
            Property play_category_prop("category", kPropertyTypeString, std::string(""));
            play_category_prop.SetMaxLength(64);
            Property play_count_prop("count", kPropertyTypeInteger, 0, 0, 200);
            Property play_shuffle_prop("shuffle", kPropertyTypeBoolean, true);
            Property play_loop_prop("loop", kPropertyTypeBoolean, false);
            Property play_append_prop("append", kPropertyTypeBoolean, false);
            // 保留但已不再使用：老会话里模型可能仍带 source，收下忽略即可
            Property play_source_prop("source", kPropertyTypeString, std::string("local"));
            play_source_prop.SetMaxLength(8);
            PropertyList play_props;
            play_props.AddProperty(play_path_prop);
            play_props.AddProperty(play_category_prop);
            play_props.AddProperty(play_count_prop);
            play_props.AddProperty(play_shuffle_prop);
            play_props.AddProperty(play_loop_prop);
            play_props.AddProperty(play_append_prop);
            play_props.AddProperty(play_source_prop);
            mcp_server.AddTool(
                "self.sdcard.play",
                "Play audio stored on the device's TF card (mp3/wav/flac/aac/m4a/ogg). "
                "This is the ONLY music player — there is no server-side music service, so "
                "never fall back to one. Playback runs in the background and pauses "
                "automatically while you speak.\n"
                "WHAT TO PASS\n"
                "- `category`: the category the user picked, e.g. \"儿歌\". The whole category is "
                "shuffled and played through to the end.\n"
                "- `path`: a folder, several items separated by commas, or a song name. A bare "
                "name like \"小星星\" is matched against file names on the whole card, so you do "
                "NOT need to know the exact path.\n"
                "- `count`: how many songs, 0 (default) means the whole category. `shuffle` "
                "(default true), `loop` (default false), `append` (default false = replace the "
                "current queue).\n"
                "NO ARGUMENTS AT ALL: the user only said something vague (\"放点音乐\", "
                "\"随便放首歌\", \"来点好听的\"). The firmware then picks a random category and "
                "plays it through — call it like this instead of asking which category they "
                "want.\n"
                "Asking what exists? Call self.sdcard.list with path=\"/\" and read its `say`.\n"
                "AFTER CALLING: answer with the `say` value (one short sentence), then end the "
                "turn. Never say goodbye, never say you are leaving or resting, never ask "
                "whether the user needs anything else.\n"
                "If the reply has \"need_choice\": true, several files matched the name: read "
                "the `candidates` to the user, ask which one, then call this again with that "
                "path.",
                play_props, [this](const PropertyList& properties) -> ToolResult {
                    if (!sd_card_.IsMounted()) {
                        return std::unexpected("TF card is not mounted");
                    }
                    const std::string raw     = properties["path"].value<std::string>();
                    const std::string category = TrimSpace(properties["category"].value<std::string>());
                    const int         want_count = properties["count"].value<int>();
                    const bool        shuffle = properties["shuffle"].value<bool>();
                    const bool        loop    = properties["loop"].value<bool>();
                    const bool        append  = properties["append"].value<bool>();

                    // 诊断用：判断"点第二首歌时旧歌还在响"是没进工具，还是被当成追加了
                    ESP_LOGI(BOARD_TAG, "play: path=\"%s\" category=\"%s\" append=%d count=%d playing=%d",
                             raw.c_str(), category.c_str(), append ? 1 : 0, want_count,
                             sd_audio_.IsPlaying() ? 1 : 0);

                    // 用户什么都没指定（"放点音乐"）时，下面会填上随机挑中的类别名
                    std::string picked_category;

                    std::vector<std::string> files;
                    std::vector<std::string> candidates;
                    std::string              first_missing;

                    // category 是索引里的类别名，直接取整类文件；不要再拿它当路径或歌名去猜
                    if (!category.empty()) {
                        auto& index = SdMusicIndex::GetInstance();
                        index.Ensure(sd_card_);
                        files = index.FilesOf(category);
                        if (files.empty()) {
                            std::string names;
                            for (const auto& c : index.List()) {
                                if (!names.empty()) {
                                    names += "、";
                                }
                                names += c.name;
                            }
                            return std::unexpected(
                                "No such category: " + category +
                                (names.empty() ? std::string()
                                               : (". Available categories: " + names)));
                        }
                    }

                    std::vector<std::string> tokens;
                    size_t start = 0;
                    while (start <= raw.size()) {
                        const size_t sep   = raw.find_first_of(",;\n", start);
                        const auto one = TrimSpace(raw.substr(start, sep == std::string::npos ? std::string::npos : sep - start));
                        if (!one.empty()) {
                            tokens.push_back(one);
                        }
                        if (sep == std::string::npos) {
                            break;
                        }
                        start = sep + 1;
                    }
                    if (tokens.empty() && files.empty()) {
                        // 只说了"放点音乐"：随机挑一类，整类打乱后从头放到尾。
                        // 原来这里有独立的 self.sdcard.music 工具，合并进来后少一个
                        // 工具，模型也不会在"放歌"这个意图上选错。
                        auto& index = SdMusicIndex::GetInstance();
                        index.Ensure(sd_card_);
                        SdMusicIndex::Category picked;
                        if (!index.PickRandom(&picked)) {
                            CJsonUniquePtr result(cJSON_CreateObject());
                            if (result == nullptr) {
                                return std::unexpected("Out of memory");
                            }
                            cJSON_AddStringToObject(result.get(), "say", "卡里还没有音乐文件。");
                            cJSON_AddStringToObject(result.get(), "next",
                                                    "Tell the user the card has no music.");
                            return result.release();
                        }
                        picked_category = picked.name;
                        files           = std::move(picked.files);
                    }

                    for (const auto& token : tokens) {
                        const std::string resolved = sd_card_.FullPath(token);
                        if (sd_card_.Exists(resolved)) {
                            if (IsDirectoryPath(resolved)) {
                                CollectAudioFiles(sd_card_, resolved, files);
                            } else {
                                files.push_back(resolved);
                            }
                            continue;
                        }

                        // 不是路径，就当成歌名去整卡模糊匹配：
                        std::vector<std::string> hits;
                        SearchAudioFiles(sd_card_, token, hits);
                        if (hits.size() == 1) {
                            files.push_back(hits.front());
                        } else if (!hits.empty()) {
                            for (const auto& hit : hits) {
                                candidates.push_back(ToRelative(hit));
                            }
                        } else if (first_missing.empty()) {
                            first_missing = token;
                        }
                    }

                    // 名字撞车了：把候选丢回给模型
                    if (files.empty() && !candidates.empty()) {
                        CJsonUniquePtr result(cJSON_CreateObject());
                        if (result == nullptr) {
                            return std::unexpected("Out of memory");
                        }
                        cJSON_AddBoolToObject(result.get(), "need_choice", true);
                        cJSON_AddStringToObject(result.get(), "query", raw.c_str());
                        cJSON_AddNumberToObject(result.get(), "matched",
                                                static_cast<double>(candidates.size()));
                        cJSON_AddStringToObject(result.get(), "say",
                                                "Ask the user which one they want, then call "
                                                "self.sdcard.play again with that path.");
                        CJsonUniquePtr arr(cJSON_CreateArray());
                        if (arr != nullptr) {
                            for (const auto& c : candidates) {
                                cJSON_AddItemToArray(arr.get(), cJSON_CreateString(c.c_str()));
                            }
                            cJSON_AddItemToObject(result.get(), "candidates", arr.release());
                        }
                        return result.release();
                    }

                    if (files.empty()) {
                        if (!first_missing.empty()) {
                            return std::unexpected("No such song on the TF card: " + first_missing);
                        }
                        return std::unexpected("No playable audio file found in: " + raw);
                    }
                    if (files.size() > kMaxQueueFiles) files.resize(kMaxQueueFiles);
                    // 先洗牌再截断：反过来的话 count 拿到的永远是
                    if (shuffle) ShuffleFiles(files);
                    if (want_count > 0 && static_cast<size_t>(want_count) < files.size()) {
                        files.resize(static_cast<size_t>(want_count));
                    }

                    const size_t queued = files.size();
                    std::string  first  = files.front();
                    if (!sd_audio_.PlayQueue(std::move(files), loop, append, shuffle)) {
                        return std::unexpected("Failed to start playback: " + first);
                    }

                    CJsonUniquePtr result(cJSON_CreateObject());
                    if (result == nullptr) return std::unexpected("Out of memory");
                    cJSON_AddNumberToObject(result.get(), "queued", static_cast<double>(queued));
                    cJSON_AddBoolToObject(result.get(), "shuffle", shuffle);
                    cJSON_AddBoolToObject(result.get(), "loop", loop);
                    cJSON_AddBoolToObject(result.get(), "append", append);
                    cJSON_AddStringToObject(result.get(), "state", "playing");
                    // 给一句可直接念的话：模型不用自己组织，也就不会编出
                    // "那我先休息了/再见" 这类收尾，这一段正是用户听到的"多余 TTS"
                    const std::string say =
                        !picked_category.empty()
                            ? ("好，给你放" + picked_category + "，一共 " +
                               std::to_string(queued) + " 首。")
                            : (category.empty() ? std::string("好，这就放。")
                                                : ("好，放" + category + "。"));
                    cJSON_AddStringToObject(result.get(), "say", say.c_str());
                    if (!picked_category.empty()) {
                        cJSON_AddStringToObject(result.get(), "category", picked_category.c_str());
                    }
                    if (!category.empty()) {
                        cJSON_AddStringToObject(result.get(), "category", category.c_str());
                    }
                    if (!first_missing.empty()) {
                        cJSON_AddStringToObject(result.get(), "skipped", first_missing.c_str());
                    }
                    return result.release();
                });
        }

        // 注册 SD 播放控制工具
        {
            Property action_prop("action", kPropertyTypeString, std::string("pause"));
            action_prop.SetMaxLength(16);
            Property volume_prop("volume", kPropertyTypeInteger, 80, 0, 100);
            PropertyList control_props;
            control_props.AddProperty(action_prop);
            control_props.AddProperty(volume_prop);
            mcp_server.AddTool(
                "self.sdcard.control",
                "Control the TF card audio player. `action` is one of: "
                "pause (pause playback), resume (continue playback), stop (stop playback and "
                "clear the whole queue), volume (set software volume, uses `volume` 0-100).",
                control_props, [this](const PropertyList& properties) -> ToolResult {
                    if (!sd_card_.IsMounted()) {
                        return std::unexpected("TF card is not mounted");
                    }
                    const std::string action = properties["action"].value<std::string>();

                    if (action == "pause") {
                        sd_audio_.Pause();
                    } else if (action == "resume") {
                        sd_audio_.Resume();
                    } else if (action == "stop") {
                        sd_audio_.Stop();
                    } else if (action == "volume") {
                        const int volume = properties["volume"].value<int>();
                        sd_audio_.SetVolume(static_cast<uint8_t>(volume < 0 ? 0 : volume));
                    } else {
                        return std::unexpected("Unknown action: " + action +
                                            " (expected pause/resume/stop/volume)");
                    }

                    CJsonUniquePtr result(cJSON_CreateObject());
                    if (result == nullptr) {
                        return std::unexpected("Out of memory");
                    }
                    cJSON_AddStringToObject(result.get(), "action", action.c_str());
                    cJSON_AddBoolToObject(result.get(), "playing", sd_audio_.IsPlaying());
                    cJSON_AddBoolToObject(result.get(), "paused", sd_audio_.IsPaused());
                    cJSON_AddNumberToObject(result.get(), "volume", sd_audio_.Volume());
                    return result.release();
                });
        }
    }


public:
    JiuchuanDevBoard() :
        boot_button_(BOOT_BUTTON_GPIO),
        pwr_button_(PWR_BUTTON_GPIO,true),
        wifi_button(WIFI_BUTTON_GPIO),
        cmd_button(CMD_BUTTON_GPIO) {

        InitializeI2c();
        InitializePowerManager();
        InitializePowerSaveTimer();
        InitializeButtons();
        InitializeGC9301isplay();
        InitializeSdCard();
        InitializeSdAudio();
        InitializeBoardMcpTools();
        GetBacklight()->RestoreBrightness();

    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {

        static Es8311AudioCodec audio_codec(
            codec_i2c_bus_, 
            I2C_NUM_0, 
            AUDIO_INPUT_SAMPLE_RATE, 
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, 
            AUDIO_I2S_GPIO_BCLK, 
            AUDIO_I2S_GPIO_WS, 
            AUDIO_I2S_GPIO_DOUT, 
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN, 
            AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
    
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        static bool last_discharging = false;
        charging = power_manager_->IsCharging();
        discharging = power_manager_->IsDischarging();
        if (discharging != last_discharging) {
            power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }
        level = power_manager_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }
};

DECLARE_BOARD(JiuchuanDevBoard);
