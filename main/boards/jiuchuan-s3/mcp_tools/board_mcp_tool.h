#ifndef _JIUCHUAN_BOARD_MCP_TOOL_H_
#define _JIUCHUAN_BOARD_MCP_TOOL_H_

#include "mcp_server.h"
#include "esp_lcd_types.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace aw { class AsyncHttpClient; }

class SdCard;
class SdAudioPlayer;
class Backlight;
struct cJSON;


/// @brief 九川 S3 板级 MCP 工具的注册与实现载体。
///
/// 工具按文件拆分在 mcp_tools/ 目录下，每个工具一个 .cc：
///   board_mcp_tool.cc  构造 + Initialize（注册全部工具、上电恢复屏状态）
///   sd_card_list.cc    self.sdcard.list
///   sd_card_play.cc    self.sdcard.play
///   sd_card_control.cc self.sdcard.player_ctl
///   screen_control.cc  self.screen.control
///   poem_random.cc     self.poem.random
///   poem_search.cc     self.poem.search
///
/// 原来散落在匿名 namespace 的纯函数 helper 提升为本类的 private static 成员，
/// 这样各工具 .cc 里的调用写法（直接写函数名）保持不变，拆文件不改逻辑。
class BoardMcpTool {
public:
    BoardMcpTool(SdCard& sd_card, SdAudioPlayer& sd_audio, esp_lcd_panel_handle_t& panel, Backlight* backlight);
    ~BoardMcpTool();

    void Initialize();

private:
    // ---- 工具处理函数 ----
    ToolResult HandleSdCardList(const PropertyList& properties);
    ToolResult HandleSdCardPlay(const PropertyList& properties);
    ToolResult HandleSdCardControl(const PropertyList& properties);
    ToolResult HandleScreenControl(const PropertyList& properties);
    void HandlePoemRandom(const PropertyList& properties, ToolDone done);
    void HandlePoemSearch(const PropertyList& properties, ToolDone done);

    // ---- 屏幕 ----
    esp_err_t ApplyScreenState(bool on);

    // ---- TF 卡 helper（sd_card_list.cc 实现，其余工具共用）----
    /// @brief 一个匹配到的音乐文件
    struct AudioMatch {
        int         score;  // 相关度，来自 SdMusicIndex::Search
        std::string name;   // 本文件名（不含目录、不含扩展名），调试/展示用
        std::string path;   // 绝对路径（带挂载点）
    };

    static bool IsDirectoryPath(const std::string& path);
    static void ShuffleFiles(std::vector<std::string>& files);
    static std::string ToLowerAscii(const std::string& s);
    static bool HasAudioExtension(const std::string& name);
    static void CollectAudioFiles(SdCard& card, const std::string& dir, std::vector<std::string>& out);
    static void SearchAudioFiles(SdCard& card, const std::string& keyword,
                                 std::vector<AudioMatch>& out, size_t limit = kMaxCandidates);
    static std::string ToRelative(const std::string& path);
    static std::string TrimSpace(const std::string& s);

    // ---- 古诗 helper（poem_random.cc / poem_search.cc 实现）----
    static std::string UrlEncode(const std::string& value);
    static void AppendQueryParam(std::string& url, const char* name, const std::string& value);
    static std::string GetJsonString(const cJSON* parent, const char* name);
    static std::expected<std::string, std::string> FormatPoem(const cJSON* poem, size_t max_lines = 0);
    static ToolResult FormatRandomPoem(const std::string& body);
    static ToolResult FormatPoemSearch(const std::string& body);
    void FetchPoemJson(const std::string& url, size_t max_bytes, ToolDone done,
                       std::function<ToolResult(const std::string&)> parse);

    // ---- 常量 ----
    // 屏状态在 NVS 中的键（与 display 模块共用 "display" 命名空间）
    inline static constexpr char kScreenStateKey[] = "screen_state";
    static_assert(sizeof(kScreenStateKey) <= 15, "NVS key name must fit in 15 characters");

    // TF 卡：一次最多排这么多首，避免模型把整个卡都塞进队列
    inline static constexpr size_t kMaxQueueFiles = 200;
    // 名字模糊匹配最多回几个候选给模型
    inline static constexpr size_t kMaxCandidates = 6;

    // 古诗接口（poetry.palemoky.com，asyncwebserver 异步 HTTP 客户端）
    inline static constexpr char kPoemApiBase[] = "https://poetry.palemoky.com";
    inline static constexpr char kPoemRandomPath[] = "/api/poems/random";
    inline static constexpr char kPoemSearchPath[] = "/api/search";
    // 同时被 AsyncHttpClient 用作 TLS 握手超时（timeout_ms / 1000）。
    // poetry.palemoky.com 在板子上握手偶发 >8s，8s 会直接握手超时（err=-3）。
    inline static constexpr int kPoemTimeoutMs = 15000;
    // 同 client 连续请求时复用连接，省掉首次之外的 TLS 握手。
    // 两次对话之间要覆盖 TTS 播放 + 用户思考时间，空闲 120s 才回收。
    inline static constexpr int kPoemKeepAliveMs = 120000;
    inline static constexpr size_t kPoemMaxResponseBytes = 8 * 1024;
    inline static constexpr size_t kPoemSearchMaxResponseBytes = 16 * 1024;
    inline static constexpr int kPoemSearchPageSize = 3;

    SdCard&                 sd_card_;
    SdAudioPlayer&          sd_audio_;
    esp_lcd_panel_handle_t& panel_;
    Backlight*              backlight_{nullptr};

    // 跨调用存活：keep-alive 连接必须留在同一个 client 上才能被下一条复用。
    std::unique_ptr<aw::AsyncHttpClient> poem_client_;
};

#endif  // _JIUCHUAN_BOARD_MCP_TOOL_H_
