#include "sd_music_index.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "cjson_utils.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

    constexpr const char* TAG = "SdMusicIndex";

    const char* kAudioExts[] = {".mp3", ".wav", ".flac", ".aac", ".m4a",
                            ".ogg", ".opus", ".ts",  ".amr", ".pcm", ".adpcm"};

                            /// @brief 判断文件名是否是音频文件
    bool HasAudioExt(const std::string& name) 
    {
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
        for (const char* e : kAudioExts) {
            if (ext == e) {
                return true;
            }
        }
        return false;
    }

    /// @brief 获取文件名
    /// @note "/儿歌/小星星.mp3" -> "小星星"
    std::string StemOf(const std::string& path) 
    {
        const size_t slash = path.find_last_of('/');
        std::string  name  = (slash == std::string::npos) ? path : path.substr(slash + 1);
        const size_t dot   = name.find_last_of('.');
        if (dot != std::string::npos && dot > 0) {
            name = name.substr(0, dot);
        }
        return name;
    }

    /// @brief 获取父目录
    std::string DirNameOf(const std::string& path) 
    {
        if (path.empty() || path == "/") {
            return "全部";
        }
        const size_t slash = path.find_last_of('/');
        return (slash == std::string::npos || slash + 1 >= path.size())
                ? path
                : path.substr(slash + 1);
    }

    /// @brief 文件路径拼接
    std::string JoinPath(const std::string& dir, const std::string& name) 
    {
        return dir == "/" ? "/" + name : dir + "/" + name;
    }

    /// @brief 大写字符转换为小写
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

}  // namespace

SdMusicIndex& SdMusicIndex::GetInstance() {
    static SdMusicIndex instance;
    return instance;
}

/// @brief 创建唯一扫描任务
void SdMusicIndex::StartScan(SdCard* card) {
    card_ = card;
    if (scanning_.exchange(true)) return;

    if (xTaskCreate(TaskEntry, "sd_music_idx", 6144, this, 2, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "创建扫描任务失败");
        scanning_ = false;
    }
}

void SdMusicIndex::TaskEntry(void* arg) {
    auto* self = static_cast<SdMusicIndex*>(arg);
    if (self->card_ != nullptr && self->card_->IsMounted()) {
        std::lock_guard<std::mutex> lock(self->mtx_);
        self->ScanWithUnlock(*self->card_);
    }
    self->scanning_ = false;
    vTaskDelete(nullptr);
}

bool SdMusicIndex::Ensure(SdCard& card) {
    if (ready_.load()) {
        return true;
    }
    std::lock_guard<std::mutex> lock(mtx_);
    if (ready_.load()) {
        return true;
    }
    ScanWithUnlock(card);
    return ready_.load();
}

/// @brief 扫描并生成索引
void SdMusicIndex::ScanWithUnlock(SdCard& card) {
    cats_.clear();
    ScanDirWithUnlock(card, "/", 0);
    WriteRootIndexLocked(card);
    ready_ = true;
    ESP_LOGI(TAG, "索引完成：%u 个类别", static_cast<unsigned>(cats_.size()));
}

/// @brief 扫描目录
void SdMusicIndex::ScanDirWithUnlock(SdCard& card, const std::string& dir, int depth) {
    if (depth > kMaxDepth) return;

    std::vector<std::string> files;    // 本目录直属的音乐
    std::vector<std::string> subdirs;

    size_t index = 0;
    while (true) {
        std::string json;
        size_t      count = 0;
        const bool  more  = card.ListDir(dir, json, 4096, count, index);
        if (count == 0) {
            break;
        }
        CJsonUniquePtr arr(cJSON_Parse(json.c_str()));
        if (arr == nullptr) {
            break;
        }
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, arr.get()) {
            if (!cJSON_IsString(item) || item->valuestring == nullptr) {
                continue;
            }
            std::string name = item->valuestring;
            if (name.empty()) {
                continue;
            }
            if (name.back() == '/') {
                name.pop_back();
                const std::string child = JoinPath(dir, name);
                // 索引自己所在的目录不算类别
                if (name != ".xiaozhi") {
                    subdirs.push_back(child);
                }
                continue;
            }
            if (name == kIndexName || name == kRootIndexName) {
                continue;  // 索引文件本身不是音乐
            }
            if (!HasAudioExt(name)) {
                continue;
            }
            if (files.size() >= kMaxFiles) {
                break;
            }
            files.push_back(JoinPath(dir, name));
        }
        index += count;
        if (!more) {
            break;
        }
    }

    if (!files.empty()) {
        Category cat;
        cat.name  = DirNameOf(dir);
        cat.path  = dir;
        cat.files = files;

        // 不同父目录下可能同名（/儿歌 和 /故事/儿歌），重名后加序号
        for (const auto& exist : cats_) {
            if (exist.name == cat.name) {
                size_t n = 2;
                std::string candidate;
                do {
                    candidate = cat.name + "(" + std::to_string(n++) + ")";
                    bool taken = std::any_of(cats_.begin(), cats_.end(),
                                             [&](const Category& c) { return c.name == candidate; });
                    if (!taken) {
                        break;
                    }
                } while (n < 100);
                cat.name = candidate;
                break;
            }
        }

        WriteDirIndexWithUnlock(card, dir, files);
        cats_.push_back(std::move(cat));
    }

    for (const auto& d : subdirs) {
        if (cats_.size() >= 64) {
            break;
        }
        ScanDirWithUnlock(card, d, depth + 1);
    }
}

/// @brief 写入目录索引
void SdMusicIndex::WriteDirIndexWithUnlock(SdCard& card, const std::string& dir,
                                       const std::vector<std::string>& files) {
    CJsonUniquePtr root(cJSON_CreateObject());
    if (root == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(root.get(), "v", 1);
    cJSON_AddStringToObject(root.get(), "dir", dir.c_str());
    cJSON_AddNumberToObject(root.get(), "count", static_cast<double>(files.size()));
    cJSON* arr = cJSON_AddArrayToObject(root.get(), "files");
    if (arr != nullptr) {
        for (const auto& f : files) {
            cJSON* one = cJSON_CreateObject();
            if (one == nullptr) {
                continue;
            }
            cJSON_AddStringToObject(one, "name", StemOf(f).c_str());
            cJSON_AddStringToObject(one, "path", f.c_str());
            cJSON_AddItemToArray(arr, one);
        }
    }

    CJsonStringUniquePtr text(cJSON_PrintUnformatted(root.get()));
    if (text == nullptr) {
        return;
    }
    const std::string path = JoinPath(dir, kIndexName);
    FILE*             fp   = card.Open(path, "w");
    if (fp == nullptr) {
        ESP_LOGW(TAG, "索引写入失败：%s", path.c_str());
        return;
    }
    card.Write(fp, text.get(), std::strlen(text.get()));
    card.Close(fp);
}

void SdMusicIndex::WriteRootIndexLocked(SdCard& card) {
    CJsonUniquePtr root(cJSON_CreateObject());
    if (root == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(root.get(), "v", 1);
    cJSON_AddNumberToObject(root.get(), "categories_count",
                            static_cast<double>(cats_.size()));

    size_t total = 0;
    cJSON* arr   = cJSON_AddArrayToObject(root.get(), "categories");
    if (arr != nullptr) {
        for (const auto& c : cats_) {
            cJSON* one = cJSON_CreateObject();
            if (one == nullptr) {
                continue;
            }
            cJSON_AddStringToObject(one, "name", c.name.c_str());
            cJSON_AddStringToObject(one, "path", c.path.c_str());
            cJSON_AddNumberToObject(one, "songs", static_cast<double>(c.files.size()));
            cJSON_AddItemToArray(arr, one);
            total += c.files.size();
        }
    }
    cJSON_AddNumberToObject(root.get(), "total_songs", static_cast<double>(total));

    CJsonStringUniquePtr text(cJSON_PrintUnformatted(root.get()));
    if (text == nullptr) {
        return;
    }
    FILE* fp = card.Open(std::string("/") + kRootIndexName, "w");
    if (fp == nullptr) {
        ESP_LOGW(TAG, "类别索引写入失败");
        return;
    }
    card.Write(fp, text.get(), std::strlen(text.get()));
    card.Close(fp);
}

/// @brief 只要有歌的类别（轻量：只有名字与数量）
std::vector<SdMusicIndex::Brief> SdMusicIndex::List() const {
    std::vector<Brief> out;
    std::lock_guard<std::mutex> lock(mtx_);
    out.reserve(cats_.size());
    for (const auto& c : cats_) {
        out.push_back({c.name, c.path, c.files.size()});
    }
    return out;
}

/// @brief 随机挑一类并拷贝它的文件列表，用于"放点音乐"
bool SdMusicIndex::PickRandom(Category* out) const {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cats_.empty()) return false;

    const size_t pick = static_cast<size_t>(esp_random()) % cats_.size();
    if (out != nullptr) {
        *out = cats_[pick];
    }
    return true;
}

/// @brief 按类别名或路径查
bool SdMusicIndex::Find(const std::string& key, Category* out) const {
    if (key.empty()) return false;

    std::lock_guard<std::mutex> lock(mtx_);
    std::string want = ToLowerAscii(key);
    while (want.size() > 1 && want.back() == '/') {
        want.pop_back();
    }

    // 1) 名字完全一致
    for (const auto& c : cats_) {
        if (ToLowerAscii(c.name) == want) {
            if (out != nullptr) *out = c;
            return true;
        }
    }
    // 2) 路径一致
    for (const auto& c : cats_) {
        if (ToLowerAscii(c.path) == want) {
            if (out != nullptr) *out = c;
            return true;
        }
    }
    // 3) 名字包含（"儿歌" 命中 "儿歌(2)"、用户说"放点儿歌"）
    for (const auto& c : cats_) {
        if (ToLowerAscii(c.name).find(want) != std::string::npos) {
            if (out != nullptr) *out = c;
            return true;
        }
    }
    return false;
}

/// @brief 该类别的全部文件（含其子目录里的）
/// @note 搜索数量受 kMaxSearchCount 限制
std::vector<std::string> SdMusicIndex::FilesOf(const std::string& key) const {
    std::vector<std::string> out;
    std::string              base;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        std::string want = ToLowerAscii(key);
        while (want.size() > 1 && want.back() == '/') {
            want.pop_back();
        }
        const Category* hit = nullptr;
        for (const auto& c : cats_) {
            if (ToLowerAscii(c.name) == want || ToLowerAscii(c.path) == want) {
                hit = &c;
                break;
            }
        }
        if (hit == nullptr) {
            for (const auto& c : cats_) {
                if (ToLowerAscii(c.name).find(want) != std::string::npos) {
                    hit = &c;
                    break;
                }
            }
        }
        if (hit == nullptr) {
            return out;
        }
        base = hit->path;
        for (const auto& c : cats_) {
            const bool same = (c.path == base);
            const bool under = c.path.size() > base.size() &&
                               c.path.compare(0, base.size(), base) == 0 &&
                               c.path[base.size()] == '/';
            if (!same && !under) {
                continue;
            }
            out.insert(out.end(), c.files.begin(), c.files.end());
            if (out.size() >= kMaxFiles) {
                out.resize(kMaxFiles);
                break;
            }
        }
    }
    return out;
}

/// @brief 根目录下模糊搜索文件
std::vector<std::string> SdMusicIndex::Search(const std::string& keyword, size_t limit) const 
{
    std::vector<std::string> out;
    const auto kw = ToLowerAscii(keyword);

    if (kw.empty()) return out;

    struct Hit {
        int         score;
        std::string path;
    };
    std::vector<Hit> hits;

    std::lock_guard<std::mutex> lock(mtx_);
    for (const auto& c : cats_) {
        for (const auto& f : c.files) {
            const std::string stem = ToLowerAscii(StemOf(f));
            const std::string full = ToLowerAscii(f);
            int score = 0;
            if (stem == kw) {
                score = 400;
            } else if (stem.rfind(kw, 0) == 0) {
                score = 300;
            } else if (stem.find(kw) != std::string::npos) {
                score = 200;
            } else if (full.find(kw) != std::string::npos) {
                score = 100;
            }
            if (score > 0) {
                hits.push_back({score, f});
            }
        }
    }
    std::stable_sort(hits.begin(), hits.end(),
                     [](const Hit& a, const Hit& b) { return a.score > b.score; });
    for (const auto& h : hits) {
        if (out.size() >= limit) {
            break;
        }
        out.push_back(h.path);
    }
    return out;
}
