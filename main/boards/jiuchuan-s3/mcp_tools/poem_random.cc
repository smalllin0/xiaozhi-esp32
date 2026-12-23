#include "board_mcp_tool.h"

#include <esp_log.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "aw/AsyncHttpClient.h"

static const char* TAG = "BoardMcpTool";

// ---- 古诗接口 helper（poetry.palemoky.com，asyncwebserver 异步 HTTP 客户端）----
//
// 接入的接口：
//   随机一首：GET /api/poems/random?lang=zh-Hans[&author=&dynasty=&type=&char=]
//     返回 {"data": {poem} | null}，data 为 null 表示没有匹配的诗
//   搜索：    GET /api/search?lang=zh-Hans&pageSize=3&q=...
//     返回 {"data": [{poem}, ...], "pagination": {...}}，pageSize 可缩小响应体
// 其中 poem 形如：
//   {"title":"...","content":["句1","句2"],
//    "author":{"name":"李白"},"dynasty":{"name":"唐"},"type":{"name":"五言律诗"}}
//
// 其余接口不作为 MCP 工具接入：
//   /api/authors   全量 1.3 万作者，设备拉不动；作者名直接作为 author 参数传即可
//   /api/dynasties、/api/types 是静态字典，合法值写进工具描述，省一次请求
//   /health、/api/stats 是运维接口，对语音工具没有意义

/// @brief 按 RFC 3986 编码查询参数值，只保留 unreserved 字符
std::string BoardMcpTool::UrlEncode(const std::string& value)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (const char c : value) {
        const unsigned char u = static_cast<unsigned char>(c);
        const bool unreserved = (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') ||
                                (u >= '0' && u <= '9') || u == '-' || u == '_' || u == '.' ||
                                u == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(u));
        } else {
            out.push_back('%');
            out.push_back(kHex[u >> 4]);
            out.push_back(kHex[u & 0x0F]);
        }
    }
    return out;
}

/// @brief 追加一个非空查询参数（自动编码）；value 为空则忽略
void BoardMcpTool::AppendQueryParam(std::string& url, const char* name, const std::string& value)
{
    if (value.empty()) return;

    url.push_back('&');
    url += name;
    url.push_back('=');
    url += UrlEncode(value);
}

/// @brief 从接口 JSON 中取出字符串字段；缺失或类型不符返回空串
std::string BoardMcpTool::GetJsonString(const cJSON* parent, const char* name)
{
    if (parent == nullptr) {
        return {};
    }
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(parent, name);
    if (cJSON_IsString(value) && value->valuestring != nullptr) {
        return value->valuestring;
    }
    return {};
}

/// @brief 把单首诗对象解析成「朝代·作者《题目》：句1句2」
/// @param max_lines 最多拼接几句，0 表示不限制；超出时在末尾加省略号
std::expected<std::string, std::string> BoardMcpTool::FormatPoem(const cJSON* poem, size_t max_lines)
{
    if (!cJSON_IsObject(poem)) {
        return std::unexpected("古诗接口返回的数据格式异常");
    }
    const std::string title = GetJsonString(poem, "title");
    const std::string author =
        GetJsonString(cJSON_GetObjectItemCaseSensitive(poem, "author"), "name");
    const std::string dynasty =
        GetJsonString(cJSON_GetObjectItemCaseSensitive(poem, "dynasty"), "name");
    const cJSON* lines = cJSON_GetObjectItemCaseSensitive(poem, "content");
    if (!cJSON_IsArray(lines)) {
        return std::unexpected("古诗接口未返回诗文内容");
    }

    std::string text;
    if (!dynasty.empty()) {
        text += dynasty + "·";
    }
    if (!author.empty()) {
        text += author;
    }
    if (!title.empty()) {
        text += "《" + title + "》";
    }
    if (!text.empty()) {
        text += "：";
    }

    size_t line_count = 0;
    bool truncated = false;
    const cJSON* line = nullptr;
    cJSON_ArrayForEach(line, lines) {
        if (!cJSON_IsString(line) || line->valuestring == nullptr) {
            continue;
        }
        if (max_lines > 0 && line_count >= max_lines) {
            truncated = true;
            break;
        }
        text += line->valuestring;
        ++line_count;
    }
    if (line_count == 0) {
        return std::unexpected("古诗接口返回的诗文为空");
    }
    if (truncated) {
        text += "……";
    }
    return text;
}

/// @brief 解析 /api/poems/random 响应
ToolResult BoardMcpTool::FormatRandomPoem(const std::string& body)
{
    CJsonUniquePtr root(cJSON_Parse(body.c_str()));
    if (root == nullptr) {
        return std::unexpected("古诗接口返回的内容无法解析");
    }
    const cJSON* data = cJSON_GetObjectItemCaseSensitive(root.get(), "data");
    if (data == nullptr || cJSON_IsNull(data)) {
        return std::unexpected("没有找到符合条件的古诗，请减少或放宽筛选条件后再试");
    }
    auto text = FormatPoem(data);
    if (!text) {
        return std::unexpected(text.error());
    }
    ESP_LOGI(TAG, "poem fetched: %u bytes", static_cast<unsigned>(text->size()));
    return *text;
}

/// @brief 异步 GET 诗歌接口，解析交给 parse；回调在 MyBackground 线程收口
void BoardMcpTool::FetchPoemJson(const std::string& url, size_t max_bytes, ToolDone done,
                                 std::function<ToolResult(const std::string&)> parse)
{
    aw::HttpClientRequest request;
    request.method = "GET";
    request.url = url;

    // client 跨调用存活（BoardMcpTool 成员），keep-alive 连接才能被下一条复用；
    // 回调状态放在 Session 里，由 lambda 的 shared_ptr 保活到事件收口。
    // 回调在 MyBackground 上串行派发，不需要加锁。finished 防止 kDone/kError 重复回调。
    struct Session {
        ToolDone done;
        std::function<ToolResult(const std::string&)> parse;
        std::string body;
        size_t max_bytes{0};
        int status{0};
        bool finished{false};
    };
    auto session = std::make_shared<Session>();
    session->done = std::move(done);
    session->parse = std::move(parse);
    session->max_bytes = max_bytes;

    const bool started = poem_client_->Start(
        request, [this, session](const aw::AsyncHttpClientEvent& ev) {
            if (session->finished) {
                return;
            }
            switch (ev.type) {
                case aw::AsyncHttpClientEvent::Type::kHead:
                    session->status = ev.head.status_code;
                    break;
                case aw::AsyncHttpClientEvent::Type::kBody:
                    if (ev.data == nullptr || ev.len == 0) {
                        break;
                    }
                    if (session->body.size() + ev.len > session->max_bytes) {
                        session->finished = true;
                        poem_client_->Cancel();
                        auto callback = std::move(session->done);
                        callback(std::unexpected("古诗响应体过大"));
                    } else {
                        session->body.append(reinterpret_cast<const char*>(ev.data), ev.len);
                    }
                    break;
                case aw::AsyncHttpClientEvent::Type::kError: {
                    session->finished = true;
                    auto callback = std::move(session->done);
                    const std::string message =
                        ev.message.empty() ? aw::HttpClientErrorToString(ev.error) : ev.message;
                    ESP_LOGE(TAG, "poem fetch error: %s (%s)",
                             aw::HttpClientErrorToString(ev.error), ev.message.c_str());
                    callback(std::unexpected("获取古诗失败: " + message));
                    break;
                }
                case aw::AsyncHttpClientEvent::Type::kDone: {
                    session->finished = true;
                    auto callback = std::move(session->done);
                    if (session->status != 200) {
                        callback(std::unexpected("古诗接口返回 HTTP " +
                                                 std::to_string(session->status)));
                        break;
                    }
                    callback(session->parse(session->body));
                    break;
                }
            }
        });
    if (!started) {
        auto callback = std::move(session->done);
        callback(std::unexpected("古诗请求发起失败"));
    }
}

// ---- 获取一首古诗，可按作者/朝代/诗体/字筛选（/api/poems/random）----

void BoardMcpTool::HandlePoemRandom(const PropertyList& properties, ToolDone done)
{
    std::string url = std::string(kPoemApiBase) + kPoemRandomPath + "?lang=zh-Hans";
    AppendQueryParam(url, "author", TrimSpace(properties["author"].value<std::string>()));
    AppendQueryParam(url, "dynasty", TrimSpace(properties["dynasty"].value<std::string>()));
    AppendQueryParam(url, "type", TrimSpace(properties["type"].value<std::string>()));
    AppendQueryParam(url, "char", TrimSpace(properties["char"].value<std::string>()));
    ESP_LOGI(TAG, "poem random: %s", url.c_str());
    FetchPoemJson(url, kPoemMaxResponseBytes, std::move(done),
                  [](const std::string& body) { return FormatRandomPoem(body); });
}
