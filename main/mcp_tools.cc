#include "mcp_tools.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <nvs.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>

#include "aw/AsyncHttpClient.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "net/http_client.h"
#include "lvgl_image.h"
#include "lvgl_theme.h"
#include "mcp_server.h"
#include "my_nvs.h"
#include "web_search_format.h"

#define TAG "MCP"

namespace {

constexpr char kTavilyToolName[] = "self.tavily.web_search";
constexpr char kTavilyApiKeyNvsKey[] = "tavily_api_key";

bool IsValidTavilyApiKey(std::string_view key) {
    return key.size() <= McpTools::kTavilyApiKeyMaxLength &&
           std::all_of(key.begin(), key.end(), [](unsigned char c) { return c > ' ' && c < 0x7f; });
}

std::string LoadTavilyApiKey() {
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) {
        return {};
    }
    char key[McpTools::kTavilyApiKeyMaxLength + 1] = {};
    std::size_t size = sizeof(key);
    auto error = nvs_get_str(nvs, kTavilyApiKeyNvsKey, key, &size);
    nvs_close(nvs);
    return error == ESP_OK && IsValidTavilyApiKey(key) ? key : "";
}

// 异步 HTTP 请求：在 MyBackground 上发起，响应体流式收集到有上限的 buffer，
// 结束时通过 done 回调交回（同为 MyBackground 线程）。不阻塞调用方。
struct AsyncFetchResult {
    bool success{false};
    int status{0};
    std::string body;
    std::string error;
};
using AsyncFetchDone = std::function<void(AsyncFetchResult)>;

void AsyncFetchRequest(const aw::HttpClientRequest& request, int timeout_ms, size_t max_body,
                       AsyncFetchDone done) {
    aw::HttpClientConfig config;
    config.timeout_ms = timeout_ms;
    config.max_body_bytes = max_body;
    config.max_buffered_bytes = max_body;
    config.keep_alive = true;
    config.keep_alive_idle_ms = netx::kHttpKeepAliveIdleMs;

    // client 来自共享池：同一 host + 同一配置的下一条请求直接复用 TCP/TLS 连接。
    // session 保活单次请求的回调状态；finished 防止 kDone/kError 重复回调。
    struct Session {
        std::shared_ptr<aw::AsyncHttpClient> client;
        AsyncFetchDone done;
        std::string body;
        int status{0};
        bool finished{false};
    };
    auto session = std::make_shared<Session>();
    session->client = netx::AcquireHttpClient(request.url, config);
    session->done = std::move(done);

    const bool started = session->client->Start(request, [session](const aw::AsyncHttpClientEvent& ev) {
        if (session->finished) return;
        switch (ev.type) {
            case aw::AsyncHttpClientEvent::Type::kHead:
                session->status = ev.head.status_code;
                break;
            case aw::AsyncHttpClientEvent::Type::kBody:
                if (ev.data == nullptr || ev.len == 0) break;
                if (session->body.size() + ev.len > session->client->GetConfig().max_buffered_bytes) {
                    session->finished = true;
                    session->client->Cancel();
                    auto callback = std::move(session->done);
                    callback({false, session->status, {},
                              "response body exceeds " + std::to_string(session->client->GetConfig().max_buffered_bytes) + " bytes"});
                } else {
                    session->body.append(reinterpret_cast<const char*>(ev.data), ev.len);
                }
                break;
            case aw::AsyncHttpClientEvent::Type::kError: {
                session->finished = true;
                auto callback = std::move(session->done);
                callback({false, session->status, {},
                          ev.message.empty() ? aw::HttpClientErrorToString(ev.error) : ev.message});
                break;
            }
            case aw::AsyncHttpClientEvent::Type::kDone: {
                session->finished = true;
                auto callback = std::move(session->done);
                callback({true, session->status, std::move(session->body), {}});
                break;
            }
        }
    });
    if (!started) {
        const auto error = session->client->LastError();
        auto callback = std::move(session->done);
        callback({false, 0, {}, aw::HttpClientErrorToString(error)});
    }
}

void SearchTavilyAsync(const PropertyList& properties, ToolDone done) {
    auto key = LoadTavilyApiKey();
    if (key.empty()) {
        done(std::unexpected("Tavily API key has been cleared"));
        return;
    }
    auto query = properties["query"].value<std::string>();
    if (query.find_first_not_of(" \t\r\n") == std::string::npos) {
        done(std::unexpected("Enter a search query"));
        return;
    }

    CJsonUniquePtr request(cJSON_CreateObject());
    if (!request || !cJSON_AddStringToObject(request.get(), "query", query.c_str()) ||
        !cJSON_AddNumberToObject(request.get(), "max_results", 3) ||
        !cJSON_AddBoolToObject(request.get(), "include_answer", true)) {
        done(std::unexpected("Could not create Tavily request"));
        return;
    }
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(request.get()));
    if (!body) {
        done(std::unexpected("Could not encode Tavily request"));
        return;
    }

    aw::HttpClientRequest req;
    req.method = "POST";
    req.url = "https://api.tavily.com/search";
    req.body_mode = aw::HttpClientBodyMode::kFixed;
    req.body = body.get();
    req.headers.push_back({"Content-Type", "application/json"});
    req.headers.push_back({"Authorization", "Bearer " + key});

    auto captured_query = query;
    AsyncFetchRequest(req, 8000, kMaxWebSearchResponseBytes,
                      [done = std::move(done), query = std::move(captured_query)](
                          AsyncFetchResult result) {
                          if (!result.success) {
                              if (result.status != 0 && result.status != 200) {
                                  done(std::unexpected("Tavily returned HTTP " +
                                                       std::to_string(result.status)));
                              } else {
                                  done(std::unexpected("Tavily request failed: " + result.error));
                              }
                              return;
                          }
                          if (result.status != 200) {
                              done(std::unexpected("Tavily returned HTTP " +
                                                   std::to_string(result.status)));
                              return;
                          }
                          auto formatted = FormatWebSearchResults(result.body, query);
                          if (!formatted) {
                              done(std::unexpected(std::move(formatted.error())));
                              return;
                          }
                          done(std::move(*formatted));
                      });
}

void SetTavilyToolEnabled(McpServer& server, bool enabled) {
    if (!enabled) {
        server.RemoveTool(kTavilyToolName);
        return;
    }
    server.AddTool(
        kTavilyToolName,
        "Search the web from this device using the configured Tavily account. "
        "Provide a concise search query. Returns an answer and source URLs with snippets.",
        PropertyList({Property("query", kPropertyTypeString).SetMaxLength(400)}),
        [](const PropertyList& properties, const McpRequestContext&, ToolDone done) {
            SearchTavilyAsync(properties, std::move(done));
        });
}

}  // namespace

bool McpTools::HasTavilyApiKey() { return !LoadTavilyApiKey().empty(); }

esp_err_t McpTools::SaveTavilyApiKey(const std::string& key) {
    if (!IsValidTavilyApiKey(key)) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool was_configured = HasTavilyApiKey();
    const bool configured = !key.empty();
    nvs_handle_t nvs;
    auto result = nvs_open("wifi", NVS_READWRITE, &nvs);
    if (result != ESP_OK) {
        return result;
    }
    if (configured) {
        result = nvs_set_str(nvs, kTavilyApiKeyNvsKey, key.c_str());
    } else {
        result = nvs_erase_key(nvs, kTavilyApiKeyNvsKey);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            result = ESP_OK;
        }
    }
    if (result == ESP_OK) {
        result = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (result == ESP_OK && was_configured != configured) {
        SetTavilyToolEnabled(McpServer::GetInstance(), configured);
    }
    return result;
}

void McpServer::AddCommonTools() {
    // *Important* To speed up the response time, we add the common tools to the beginning of
    // the tools list to utilize the prompt cache.
    // **重要** 为了提升响应速度，我们把常用的工具放在前面，利用 prompt cache 的特性。

    // Backup the original tools list and restore it after adding the common tools.
    decltype(tools_) original_tools;
    {
        std::lock_guard lock(tools_mutex_);
        original_tools.swap(tools_);
    }
    auto& board = Board::GetInstance();

    // Do not add custom tools here.
    // Custom tools must be added in the board's InitializeTools function.

    AddTool("self.get_device_status",
            "Provides the real-time information of the device, including the current status of the "
            "audio speaker, screen, battery, network, and why the device last restarted.\n"
            "Use this tool for: \n"
            "1. Answering questions about current condition (e.g. what is the current volume of "
            "the audio speaker?)\n"
            "2. Answering why the device rebooted or restarted - whether it was powered on, "
            "reset by its button, or crashed. This is about the device, not about the "
            "conversation.\n"
            "3. As the first step to control the device (e.g. turn up / down the volume of the "
            "audio speaker, etc.)",
            PropertyList(), [&board](const PropertyList& properties) -> ReturnValue {
                return board.GetDeviceStatusJson();
            });

    AddTool("self.audio_speaker.set_volume",
            "Set the volume of the audio speaker. If the current volume is unknown, you must call "
            "`self.get_device_status` tool first and then call this tool.",
            PropertyList({Property("volume", kPropertyTypeInteger, 0, 100)}),
            [&board](const PropertyList& properties) -> ReturnValue {
                auto codec = board.GetAudioCodec();
                codec->SetOutputVolume(properties["volume"].value<int>());
                return true;
            });

    auto backlight = board.GetBacklight();
    if (backlight) {
        AddTool("self.screen.set_brightness", "Set the brightness of the screen.",
                PropertyList({Property("brightness", kPropertyTypeInteger, 0, 100)}),
                [backlight](const PropertyList& properties) -> ReturnValue {
                    uint8_t brightness =
                        static_cast<uint8_t>(properties["brightness"].value<int>());
                    backlight->SetBrightness(brightness, true);
                    return true;
                });
    }

#ifdef HAVE_LVGL
    auto display = board.GetDisplay();
    if (display && display->GetTheme() != nullptr) {
        AddTool("self.screen.set_theme",
                "Set the theme of the screen. The theme can be `light` or `dark`.",
                PropertyList({Property("theme", kPropertyTypeString)}),
                [display](const PropertyList& properties) -> ReturnValue {
                    auto theme_name = properties["theme"].value<std::string>();
                    auto& theme_manager = LvglThemeManager::GetInstance();
                    auto theme = theme_manager.GetTheme(theme_name);
                    if (theme != nullptr) {
                        display->SetTheme(theme);
                        return true;
                    }
                    return false;
                });
    }

    auto camera = board.GetCamera();
    if (camera) {
        AddTool("self.camera.take_photo",
                "Always remember you have a camera. If the user asks you to see something, use "
                "this tool to take a photo and then explain it.\n"
                "Args:\n"
                "  `question`: The question that you want to ask about the photo.\n"
                "Return:\n"
                "  A JSON object that provides the photo information.",
                PropertyList({Property("question", kPropertyTypeString)}),
                [](const PropertyList& properties, const McpRequestContext& context) -> ToolResult {
                    auto camera = Board::GetInstance().GetCamera();
                    if (camera == nullptr) {
                        return std::unexpected("Camera unavailable");
                    }
                    // Lower the priority to do the camera capture
                    TaskPriorityReset priority_reset(1);

                    if (!camera->Capture()) {
                        return std::unexpected("Failed to capture photo");
                    }
                    auto question = properties["question"].value<std::string>();
                    auto result = context.vision ? camera->Explain(question, context.vision->url,
                                                                   context.vision->token)
                                                 : camera->Explain(question);
                    if (!result) {
                        return std::unexpected(std::move(result.error()));
                    }
                    return std::move(*result);
                });
    }
#endif

    if (McpTools::HasTavilyApiKey()) {
        SetTavilyToolEnabled(*this, true);
    }

    // Restore the original tools list to the end of the tools list
    std::lock_guard lock(tools_mutex_);
    tools_.insert(tools_.end(), std::make_move_iterator(original_tools.begin()),
                  std::make_move_iterator(original_tools.end()));
}

void McpServer::AddUserOnlyTools() {
    // System tools
    AddUserOnlyTool("self.get_system_info", "Get the system information", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& board = Board::GetInstance();
                        return board.GetSystemInfoJson();
                    });

    AddUserOnlyTool("self.reboot", "Reboot the system", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& app = Application::GetInstance();
                        app.Schedule([&app]() {
                            ESP_LOGW(TAG, "User requested reboot");
                            vTaskDelay(pdMS_TO_TICKS(1000));

                            app.Reboot();
                        });
                        return true;
                    });

    // Firmware upgrade
    AddUserOnlyTool(
        "self.upgrade_firmware",
        "Upgrade firmware from a specific URL. This will download and install the firmware, then "
        "reboot the device.",
        PropertyList({Property("url", kPropertyTypeString,
                               "The URL of the firmware binary file to download and install")}),
        [this](const PropertyList& properties) -> ReturnValue {
            auto url = properties["url"].value<std::string>();
            ESP_LOGI(TAG, "User requested firmware upgrade from URL: %s", url.c_str());

            auto& app = Application::GetInstance();
            app.Schedule([url, &app]() {
                bool success = app.UpgradeFirmware(url);
                if (!success) {
                    ESP_LOGE(TAG, "Firmware upgrade failed");
                }
            });

            return true;
        });

    // Display control
#ifdef HAVE_LVGL
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr && display->SupportsGuiOperations()) {
        AddUserOnlyTool("self.screen.get_info",
                        "Information about the screen, including width, height, etc.",
                        PropertyList(), [display](const PropertyList& properties) -> ReturnValue {
                            cJSON* json = cJSON_CreateObject();
                            cJSON_AddNumberToObject(json, "width", display->width());
                            cJSON_AddNumberToObject(json, "height", display->height());
                            cJSON_AddBoolToObject(json, "monochrome", display->IsMonochrome());
                            return json;
                        });

#if CONFIG_LV_USE_SNAPSHOT
        AddUserOnlyTool(
            "self.screen.snapshot", "Snapshot the screen and upload it to a specific URL",
            PropertyList({Property("url", kPropertyTypeString),
                          Property("quality", kPropertyTypeInteger, 80, 1, 100)}),
            [display](const PropertyList& properties, const McpRequestContext&,
                      ToolDone done) {
                auto url = properties["url"].value<std::string>();
                auto quality = properties["quality"].value<int>();

                std::string jpeg_data;
                if (!display->SnapshotToJpeg(jpeg_data, quality)) {
                    done(std::unexpected("Failed to snapshot screen"));
                    return;
                }

                ESP_LOGI(TAG, "Upload snapshot %u bytes to %s", jpeg_data.size(), url.c_str());

                // 一次性构造 multipart/form-data 主体，用固定长度发出。
                // 异步客户端的 WriteBody 要等底层连接建立才可用，不能边建边写。
                const std::string boundary = "----ESP32_SCREEN_SNAPSHOT_BOUNDARY";
                std::string body;
                body += "--" + boundary + "\r\n";
                body += "Content-Disposition: form-data; name=\"file\"; "
                        "filename=\"screenshot.jpg\"\r\n";
                body += "Content-Type: image/jpeg\r\n\r\n";
                body += jpeg_data;
                body += "\r\n--" + boundary + "--\r\n";

                aw::HttpClientRequest req;
                req.method = "POST";
                req.url = url;
                req.body_mode = aw::HttpClientBodyMode::kFixed;
                req.body = std::move(body);
                req.headers.push_back(
                    {"Content-Type", "multipart/form-data; boundary=" + boundary});

                AsyncFetchRequest(req, 10000, 16 * 1024,
                                  [done = std::move(done)](AsyncFetchResult result) {
                                      if (!result.success) {
                                          done(std::unexpected("Failed to upload screenshot: " +
                                                               result.error));
                                          return;
                                      }
                                      if (result.status != 200) {
                                          done(std::unexpected("Unexpected status code: " +
                                                               std::to_string(result.status)));
                                          return;
                                      }
                                      ESP_LOGI(TAG, "Snapshot screen result: %s",
                                               result.body.c_str());
                                      done(true);
                                  });
            });

        AddUserOnlyTool(
            "self.screen.preview_image", "Preview an image on the screen",
            PropertyList({Property("url", kPropertyTypeString)}),
            [display](const PropertyList& properties, const McpRequestContext&,
                      ToolDone done) {
                auto url = properties["url"].value<std::string>();

                aw::HttpClientRequest req;
                req.method = "GET";
                req.url = url;

                // 图片数据仍在 std::string 里（PSRAM/堆由 std::string 管理），成功后
                // 复制到 heap_caps 缓冲再交给 LvglAllocatedImage 接管所有权。
                constexpr size_t kMaxImageBytes = 4 * 1024 * 1024;
                AsyncFetchRequest(req, 10000, kMaxImageBytes,
                                  [display, url, done = std::move(done)](
                                      AsyncFetchResult result) {
                                      if (!result.success) {
                                          done(std::unexpected("Failed to download image: " + url +
                                                               " (" + result.error + ")"));
                                          return;
                                      }
                                      if (result.status != 200) {
                                          done(std::unexpected("Unexpected status code: " +
                                                               std::to_string(result.status)));
                                          return;
                                      }
                                      auto* buffer = static_cast<uint8_t*>(
                                          heap_caps_malloc(result.body.size(), MALLOC_CAP_8BIT));
                                      if (buffer == nullptr) {
                                          done(std::unexpected("Failed to allocate memory for image: " +
                                                               url));
                                          return;
                                      }
                                      std::memcpy(buffer, result.body.data(), result.body.size());
                                      auto image = std::make_unique<LvglAllocatedImage>(
                                          buffer, result.body.size());
                                      if (!image->IsValid()) {
                                          done(std::unexpected("Downloaded image is invalid: " + url));
                                          return;
                                      }
                                      display->SetPreviewImage(std::move(image));
                                      done(true);
                                  });
            });
#endif  // CONFIG_LV_USE_SNAPSHOT
    }
#endif  // HAVE_LVGL

    // Assets download url (always registered — Settings storage works regardless of partition
    // layout)
    AddUserOnlyTool("self.assets.set_download_url", "Set the download url for the assets",
                    PropertyList({Property("url", kPropertyTypeString)}),
                    [](const PropertyList& properties) -> ReturnValue {
                        auto url = properties["url"].value<std::string>();
                        MyNVS settings("assets", NVS_READWRITE);
                        settings.write("download_url", url);
                        return true;
                    });
}
