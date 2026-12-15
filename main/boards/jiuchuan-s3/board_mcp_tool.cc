#include "board_mcp_tool.h"

#include <esp_log.h>
#include <esp_random.h>
#include <sys/stat.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "sd_audio_player.h"
#include "sd_card.h"
#include "sd_music_index.h"
#include "my_nvs.h"
#include "backlight.h"
#include "esp_lcd_panel_ops.h"
 #include "esp_check.h"

static const char* TAG = "BoardMcpTool";

namespace {

    // 屏状态在 NVS 中的键（与 display 模块共用 "display" 命名空间）
    static constexpr char kScreenStateKey[] = "screen_state";
    static_assert(sizeof(kScreenStateKey) <= NVS_KEY_NAME_MAX_SIZE,
                  "NVS key name must fit in 15 characters");

    // 一次最多排这么多首，避免模型把整个卡都塞进队列。
    // 一类歌通常几十首，放到 200 才能满足"这一类放完"
    constexpr size_t kMaxQueueFiles = 200;

    // 名字模糊匹配最多回几个候选给模型
    constexpr size_t kMaxCandidates = 6;

    /// @brief 路径是否为目录
    bool IsDirectoryPath(const std::string& path) 
    {
        struct stat st = {};
        return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }

    /// @brief 洗牌，打乱文件顺序
    void ShuffleFiles(std::vector<std::string>& files) 
    {
        for (size_t i = files.size(); i > 1; --i) {
            const size_t j = static_cast<size_t>(esp_random()) % i;
            std::swap(files[i - 1], files[j]);
        }
    }

    

    ///@brief 将字符串转为小写
    std::string ToLowerAscii(const std::string& s) 
    {
        std::string out = s;
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return out;
    }

    /// @brief 路径是否为音频文件
    /// @note 增加音频文件需要更新这个函数
    bool HasAudioExtension(const std::string& name) 
    {
        static const char* kExts[] = {".mp3",  ".wav", ".flac", ".aac", ".m4a",  ".ogg",
                                    ".opus", ".ts",  ".amr",  ".pcm", ".adpcm"};
        const size_t dot = name.find_last_of('.');
        if (dot == std::string::npos) return false;

        std::string ext = ToLowerAscii(name.substr(dot + 1));

        for (const char* e : kExts) {
            if (ext == e) return true;
        }
        return false;
    }

    /// @brief 收集目录下的音频文件（只扫一层，跳过子目录）
    void CollectAudioFiles(SdCard& card, const std::string& dir, std::vector<std::string>& out) 
    {
        size_t index = 0;
        while (out.size() < kMaxQueueFiles) {
            std::string json;
            size_t count = 0;
            const bool more = card.ListDir(dir, json, 4096, count, index);
            if (count == 0) {
                break;
            }

            CJsonUniquePtr entries(cJSON_Parse(json.c_str()));
            cJSON* item = nullptr;
            cJSON_ArrayForEach (item, entries.get()) {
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

    /// @brief 取文件名主干："/儿歌/小星星.mp3" -> "小星星"
    std::string FileStem(const std::string& path) 
    {
        const size_t slash = path.find_last_of('/');
        std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
        const size_t dot = name.find_last_of('.');
        if (dot != std::string::npos && dot > 0) {
            name = name.substr(0, dot);
        }
        return name;
    }

    /// @brief 在整张卡里按名字找歌，结果按匹配度降序
    /// @note 走开机建好的索引，不再每次遍历整卡；索引没就绪时 Ensure() 会补扫一次
    void SearchAudioFiles(SdCard& card, const std::string& keyword, std::vector<std::string>& out, size_t limit = kMaxCandidates) 
    {
        const std::string kw = ToLowerAscii(FileStem(keyword));
        if (kw.empty()) return;

        auto& index = SdMusicIndex::GetInstance();
        index.Ensure(card);
        for (const auto& path : index.Search(kw, limit)) {
            out.push_back(path.empty() ? path : card.FullPath(path));
        }
    }

    /// @brief 把绝对路径收敛成相对挂载点的形式（"/sdcard/儿歌/a.mp3" -> "/儿歌/a.mp3"）
    std::string ToRelative(const std::string& path) 
    {
        const std::string mount = SdCard::kMountPoint;
        if (path.compare(0, mount.size(), mount) != 0) {
            return path;
        }
        std::string rel = path.substr(mount.size());
        return rel.empty() ? "/" : rel;
    }

    /// @brief 删除空白字符
    std::string TrimSpace(const std::string& s) {
        const size_t begin = s.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos) {
            return "";
        }
        const size_t end = s.find_last_not_of(" \t\r\n");
        return s.substr(begin, end - begin + 1);
    }

}  // namespace

BoardMcpTool::BoardMcpTool(SdCard& sd_card, SdAudioPlayer& sd_audio, esp_lcd_panel_handle_t& panel,
                           Backlight* backlight)
    : sd_card_(sd_card)
    , sd_audio_(sd_audio) 
    , panel_(panel)
    , backlight_(backlight)
{
}

/// @brief 初始化，注册 MCP 工具
void BoardMcpTool::Initialize() 
{
    auto& mcp_server = McpServer::GetInstance();

    // 注册查询 SD 工具
    {
        // 1. 路径参数，限制路径深度，避免内存黑洞
        Property path_prop("path", kPropertyTypeString, std::string("/"));
        path_prop.SetMaxLength(2048);
        // 2. 索引参数
        Property index_prop("index", kPropertyTypeInteger, 0, 0, 65535);

        PropertyList props;
        props.AddProperty(path_prop);
        props.AddProperty(index_prop);

        mcp_server.AddTool(
            "self.sdcard.list",
            R"(Look inside the device's TF card.
                ANSWER "有哪些音乐" WITH path="/": the reply then also carries `categories`
                (name + path + songs) and a ready-to-read `say`. Read `say` out, stop, and let
                the user choose; when they name one, call self.sdcard.play with
                category=<name>.
                Other directories: `entries` are full paths relative to /sdcard (folders end
                with '/', ready to pass to self.sdcard.play).
                `path` is relative to the mount point, "/" is the root. If the reply has
                "more": true, call again with `index` = the returned "next".
                End the turn after answering: never say goodbye, never say you are leaving or
                resting, never ask whether the user needs anything else.)",
            props, 
            [this](const PropertyList& properties) -> ToolResult {
                return HandleSdCardList(properties);
            }
        );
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
            R"(Play audio stored on the device's TF card (mp3/wav/flac/aac/m4a/ogg).
                This is the ONLY music player — there is no server-side music service, so
                never fall back to one. Playback runs in the background and pauses
                automatically while you speak.
                WHAT TO PASS
                - `category`: the category the user picked, e.g. "儿歌". The whole category is
                shuffled and played through to the end.
                - `path`: a folder, several items separated by commas, or a song name. A bare
                name like "小星星" is matched against file names on the whole card, so you do
                NOT need to know the exact path.
                - `count`: how many songs, 0 (default) means the whole category. `shuffle`
                (default true), `loop` (default false), `append` (default false = replace the
                current queue).
                NO ARGUMENTS AT ALL: the user only said something vague ("放点音乐",
                "随便放首歌", "来点好听的"). The firmware then picks a random category and
                plays it through — call it like this instead of asking which category they
                want.
                Asking what exists? Call self.sdcard.list with path="/" and read its `say`.
                AFTER CALLING: answer with the `say` value (one short sentence), then end the
                turn. Never say goodbye, never say you are leaving or resting, never ask
                whether the user needs anything else.
                If the reply has "need_choice": true, several files matched the name: read
                the `candidates` to the user, ask which one, then call this again with that
                path.)",
            play_props, [this](const PropertyList& properties) -> ToolResult {
                return HandleSdCardPlay(properties);
            }
        );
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
            "self.sdcard.player_ctl",
            R"(Control the TF card audio player. `action` is one of: "
                "pause (pause playback), resume (continue playback), stop (stop playback and "
                "clear the whole queue), volume (set software volume, uses `volume` 0-100).)",
            control_props, 
            [this](const PropertyList& properties) -> ToolResult {
                return HandleSdCardControl(properties);
            }
        );
    }

    // 注册屏幕控制工具
    {
        Property cmd("control", kPropertyTypeBoolean, true);
        PropertyList control_props;
        control_props.AddProperty(cmd);
        mcp_server.AddTool(
            "self.screen.control",
            R"(Control the screen. `control` is a boolean value, `true` to turn on the screen, `false` to turn off the screen.)",
            control_props,
            [this](const PropertyList& properties) -> ToolResult{
                return HandleScreenControl(properties);
            }
        );
    }

    ESP_LOGI(TAG, "Board MCP tools registered");

    // 回读 NVS 中上次的屏状态并恢复一次（Initialize 在 panel 创建后调用，可直接使用）
    MyNVS settings("display", NVS_READONLY);
    const bool screen_on = [&](){ bool v = (true); settings.read(kScreenStateKey, v); return v; }();
    esp_err_t ret = ApplyScreenState(screen_on);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Restore screen state failed: %s", esp_err_to_name(ret));
    }
    if (screen_on) {
        backlight_->RestoreBrightness();
    } else {
        backlight_->SetBrightness(0);
    }
}


ToolResult BoardMcpTool::HandleSdCardList(const PropertyList& properties) {
    if (!sd_card_.IsMounted()) {
        return std::unexpected("TF card is not mounted");
    }

    const std::string path = properties["path"].value<std::string>();
    const int index = properties["index"].value<int>();

    if (!sd_card_.Exists(path)) {
        return std::unexpected("No such directory on the TF card: " + path);
    }

    // 一次最多 4 KB
    std::string entries_json;
    size_t count = 0;
    const bool more = sd_card_.ListDir(path, entries_json, 4096, count, static_cast<size_t>(index));

    CJsonUniquePtr result(cJSON_CreateObject());
    if (result == nullptr) {
        return std::unexpected("Out of memory");
    }
    cJSON_AddStringToObject(result.get(), "path", path.c_str());
    cJSON_AddBoolToObject(result.get(), "more", more);
    if (more) {
        cJSON_AddNumberToObject(result.get(), "next", static_cast<double>(index) + static_cast<double>(count));
    }

    // ListDir 只给出裸文件名，模型拿去直接调 play 会解析到错误的目录。
    // 这里补成相对挂载点的完整路径（"/music/a.mp3"），条目可直接回填给 play。
    const std::string mount = SdCard::kMountPoint;
    std::string rel_dir = sd_card_.FullPath(path);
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
        size_t kept = 0;
        cJSON_ArrayForEach (item, entries.get()) {
            if (!cJSON_IsString(item) || item->valuestring == nullptr) {
                continue;
            }
            const std::string name = item->valuestring;
            // 索引文件是固件自己写的，别让模型看见
            if (name == SdMusicIndex::kIndexName || name == SdMusicIndex::kRootIndexName) {
                continue;
            }
            const std::string joined = rel_dir + "/" + name;
            if (filtered != nullptr) {
                cJSON_AddItemToArray(filtered.get(), cJSON_CreateString(joined.c_str()));
            }
            ++kept;
        }
        cJSON_AddNumberToObject(result.get(), "count", static_cast<double>(kept));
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
        std::string say;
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
                    cJSON_AddNumberToObject(one, "songs", static_cast<double>(cats[i].songs));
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
}

ToolResult BoardMcpTool::HandleSdCardPlay(const PropertyList& properties) {
    if (!sd_card_.IsMounted()) {
        return std::unexpected("TF card is not mounted");
    }
    const std::string raw = properties["path"].value<std::string>();
    const std::string category = TrimSpace(properties["category"].value<std::string>());
    const int want_count = properties["count"].value<int>();
    const bool shuffle = properties["shuffle"].value<bool>();
    const bool loop = properties["loop"].value<bool>();
    const bool append = properties["append"].value<bool>();

    // 诊断用：判断"点第二首歌时旧歌还在响"是没进工具，还是被当成追加了
    ESP_LOGI(TAG, "play: path=\"%s\" category=\"%s\" append=%d count=%d playing=%d", raw.c_str(),
             category.c_str(), append ? 1 : 0, want_count, sd_audio_.IsPlaying() ? 1 : 0);

    // 用户什么都没指定（"放点音乐"）时，下面会填上随机挑中的类别名
    std::string picked_category;

    std::vector<std::string> files;
    std::vector<std::string> candidates;
    std::string first_missing;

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
                (names.empty() ? std::string() : (". Available categories: " + names)));
        }
    }

    std::vector<std::string> tokens;
    size_t start = 0;
    while (start <= raw.size()) {
        const size_t sep = raw.find_first_of(",;\n", start);
        const auto one = TrimSpace(
            raw.substr(start, sep == std::string::npos ? std::string::npos : sep - start));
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
            cJSON_AddStringToObject(result.get(), "next", "Tell the user the card has no music.");
            return result.release();
        }
        picked_category = picked.name;
        files = std::move(picked.files);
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
        cJSON_AddNumberToObject(result.get(), "matched", static_cast<double>(candidates.size()));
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
    if (files.size() > kMaxQueueFiles)
        files.resize(kMaxQueueFiles);
    // 先洗牌再截断：反过来的话 count 拿到的永远是
    if (shuffle)
        ShuffleFiles(files);
    if (want_count > 0 && static_cast<size_t>(want_count) < files.size()) {
        files.resize(static_cast<size_t>(want_count));
    }

    const size_t queued = files.size();
    std::string first = files.front();
    if (!sd_audio_.PlayQueue(std::move(files), loop, append, shuffle)) {
        return std::unexpected("Failed to start playback: " + first);
    }

    CJsonUniquePtr result(cJSON_CreateObject());
    if (result == nullptr)
        return std::unexpected("Out of memory");
    cJSON_AddNumberToObject(result.get(), "queued", static_cast<double>(queued));
    cJSON_AddBoolToObject(result.get(), "shuffle", shuffle);
    cJSON_AddBoolToObject(result.get(), "loop", loop);
    cJSON_AddBoolToObject(result.get(), "append", append);
    cJSON_AddStringToObject(result.get(), "state", "playing");
    // 给一句可直接念的话：模型不用自己组织，也就不会编出
    // "那我先休息了/再见" 这类收尾，这一段正是用户听到的"多余 TTS"
    const std::string say =
        !picked_category.empty()
            ? ("好，给你放" + picked_category + "，一共 " + std::to_string(queued) + " 首。")
            : (category.empty() ? std::string("好，这就放。") : ("好，放" + category + "。"));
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
}

ToolResult BoardMcpTool::HandleSdCardControl(const PropertyList& properties) 
{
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
}

esp_err_t BoardMcpTool::ApplyScreenState(bool on)
{
    esp_err_t ret = ESP_OK;
    if (panel_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (on) {
        // 开屏：先退出睡眠（SLPOUT），再开显示（DISPON）
        backlight_->RestoreBrightness();
        ret = esp_lcd_panel_disp_sleep(panel_, false);
        if (ret == ESP_OK) {
            ret = esp_lcd_panel_disp_on_off(panel_, true);
        }
    } else {
        // 关屏：先关显示（DISPOFF），再进睡眠（SLPIN）
        backlight_->SetBrightness(0);
        ret = esp_lcd_panel_disp_on_off(panel_, false);
        if (ret == ESP_OK) {
            ret = esp_lcd_panel_disp_sleep(panel_, true);
        }
    }
    return ret;
}

ToolResult BoardMcpTool::HandleScreenControl(const PropertyList& properties)
{
    auto cmd = properties["control"].value<bool>();

    esp_err_t ret = ApplyScreenState(cmd);
    if (cmd) {

    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Screen control failed: %s", esp_err_to_name(ret));
        return std::unexpected("Screen control failed: " + std::string(esp_err_to_name(ret)));
    }

    // 屏状态持久化到 NVS，供开机恢复使用
    MyNVS settings("display", NVS_READWRITE);
    settings.write(kScreenStateKey, cmd);

    CJsonUniquePtr result(cJSON_CreateObject());
    if (result == nullptr) {
        return std::unexpected("Out of memory");
    }
    cJSON_AddStringToObject(result.get(), "cmd", "success");
    cJSON_AddStringToObject(result.get(), "status", cmd ? "on" : "off");
    return result.release();
}
