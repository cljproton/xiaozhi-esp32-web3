#include "web3_internal.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr const char* kTag = "web3_news";
constexpr const char* kNvsNamespace = "web3";
constexpr const char* kCfgKey = "news_cfg";
constexpr const char* kCacheKey = "news_cache";
constexpr size_t kMaxItemsPerSource = 10;
constexpr size_t kMaxSeen = 128;
constexpr size_t kMaxPending = 100;  // 队列加大，减少丢弃

// 固定的源顺序，NewsJson 按它输出
const char* const kSources[] = {"金色财经", "Odaily"};

struct Item {
    std::string source;
    std::string id;
    std::string text;
    int64_t publish_ms = 0;  // 新闻发布时间戳(ms)
};

std::mutex g_mutex;
std::map<std::string, std::vector<Item>> g_cache;
std::vector<std::string> g_seen;  // "source:id"
std::vector<web3::NewsItem> g_pending;
web3::NewsBroadcastConfig g_cfg;
bool g_cfg_loaded = false;
std::function<void(const std::string&, bool, int64_t)> g_speaker;

std::string SeenKey(const std::string& source, const std::string& id) {
    return source + ":" + id;
}

bool IsSeenLocked(const std::string& key) {
    return std::find(g_seen.begin(), g_seen.end(), key) != g_seen.end();
}

void MarkSeenLocked(const std::string& key) {
    if (key.empty() || IsSeenLocked(key)) {
        return;
    }
    if (g_seen.size() >= kMaxSeen) {
        g_seen.erase(g_seen.begin());
    }
    g_seen.push_back(key);
}

// 按 UTF-8 字符边界截断，避免半个汉字
std::string NormalizeText(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if (c == '\n' || c == '\r' || c == '\t') {
            out.push_back(' ');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string JsonString(cJSON* obj, const char* key) {
    cJSON* item = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        return item->valuestring;
    }
    if (cJSON_IsNumber(item)) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", (long long)item->valuedouble);
        return buf;
    }
    return "";
}

constexpr const char* kNvsJinseCursorKey = "jinse_cur";

// 从金色财经响应中提取 top_id（增量游标）和 new 计数（ground truth）
static std::string ParseJinseTopId(const std::string& body, int& news_count) {
    news_count = 0;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return "";
    std::string id = JsonString(root, "top_id");
    cJSON* news = cJSON_GetObjectItem(root, "news");
    if (cJSON_IsNumber(news)) news_count = news->valueint;
    cJSON_Delete(root);
    return id;
}

std::vector<Item> ParseJinse(const std::string& body) {
    std::vector<Item> items;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return items;
    }
    cJSON* list = cJSON_GetObjectItem(root, "list");
    cJSON* group = cJSON_IsArray(list) ? cJSON_GetArrayItem(list, 0) : nullptr;
    cJSON* lives = cJSON_IsObject(group) ? cJSON_GetObjectItem(group, "lives") : nullptr;
    if (cJSON_IsArray(lives)) {
        for (cJSON* live = lives->child; live != nullptr && items.size() < kMaxItemsPerSource;
             live = live->next) {
            cJSON* content = cJSON_GetObjectItem(live, "content");
            if (!cJSON_IsString(content) || content->valuestring[0] == '\0') {
                continue;
            }
            Item item;
            item.source = "金色财经";
            item.id = JsonString(live, "id");
            item.text = NormalizeText(content->valuestring);
            // created_at 可能是秒/毫秒时间戳或字符串
            cJSON* created = cJSON_GetObjectItem(live, "created_at");
            if (cJSON_IsNumber(created)) {
                int64_t ts = (int64_t)created->valuedouble;
                item.publish_ms = (ts < 100000000000LL) ? ts * 1000 : ts;  // 秒->毫秒
            }
            items.push_back(item);
        }
    }
    cJSON_Delete(root);
    return items;
}

// 去除 HTML 标签（Odaily content 为 HTML 格式）
static std::string StripHtml(const std::string& html) {
    std::string out;
    out.reserve(html.size());
    bool in_tag = false;
    for (size_t i = 0; i < html.size(); ++i) {
        char c = html[i];
        if (c == '<') { in_tag = true; continue; }
        if (c == '>') { in_tag = false; continue; }
        if (!in_tag) {
            // 处理常见 HTML 实体
            if (html.compare(i, 5, "&nbsp;") == 0) { out += ' '; i += 4; continue; }
            if (html.compare(i, 4, "&amp;") == 0) { out += '&'; i += 3; continue; }
            if (html.compare(i, 4, "&lt;") == 0) { out += '<'; i += 3; continue; }
            if (html.compare(i, 4, "&gt;") == 0) { out += '>'; i += 3; continue; }
            out += c;
        }
    }
    return out;
}

std::vector<Item> ParseOdaily(const std::string& body) {
    std::vector<Item> items;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return items;
    }
    // 校验官方 API 响应状态
    cJSON* code = cJSON_GetObjectItem(root, "code");
    if (!cJSON_IsNumber(code) || code->valueint != 200) {
        cJSON_Delete(root);
        return items;
    }
    cJSON* data = cJSON_GetObjectItem(root, "data");
    cJSON* list = cJSON_IsObject(data) ? cJSON_GetObjectItem(data, "list") : nullptr;
    if (cJSON_IsArray(list)) {
        for (cJSON* item_json = list->child; item_json != nullptr && items.size() < kMaxItemsPerSource;
             item_json = item_json->next) {
            cJSON* title = cJSON_GetObjectItem(item_json, "title");
            if (!cJSON_IsString(title) || title->valuestring[0] == '\0') {
                continue;
            }
            // 标题 + 正文（去 HTML 标签），正文过长时截断
            std::string text = NormalizeText(title->valuestring);
            cJSON* content = cJSON_GetObjectItem(item_json, "content");
            if (cJSON_IsString(content) && content->valuestring[0] != '\0') {
                std::string body = NormalizeText(StripHtml(content->valuestring));
                if (!body.empty()) {
                    // 避免正文重复标题前缀 "Odaily星球日报讯"
                    size_t p = body.find("讯 ");
                    if (p != std::string::npos && p < 20) body = body.substr(p + 2);
                    if (body.size() > 200) body.resize(200);
                    text += "。" + body;
                }
            }
            Item item;
            item.source = "Odaily";
            item.id = JsonString(item_json, "id");
            item.text = text;
            cJSON* pub = cJSON_GetObjectItem(item_json, "publishTimestamp");
            if (cJSON_IsNumber(pub)) item.publish_ms = (int64_t)pub->valuedouble;
            items.push_back(item);
        }
    }
    cJSON_Delete(root);
    return items;
}

void Store(const std::string& source, std::vector<Item> items) {
    if (items.empty()) {
        return;  // 该源失败时保留上一轮缓存
    }
    std::lock_guard<std::mutex> lock(g_mutex);

    // 启动后首次调用：把现有缓存全部标记为已见，不再入队播报
    static bool s_first_store = true;
    if (s_first_store) {
        s_first_store = false;
        for (const auto& item : items) {
            std::string key = item.id.empty() ? (source + ":t:" + item.text) : SeenKey(source, item.id);
            if (!IsSeenLocked(key)) {
                MarkSeenLocked(key);  // 标记为已见，不入队
            }
        }
        g_cache[source] = std::move(items);
        // 立即落盘缓存，供下次启动复用（但 seen 不落盘）
        return;
    }

    // [METRIC] ingest: 记录本次新到条数
    ESP_LOGI(kTag, "[WEB3_METRIC] ingest src=%s recv_ms=%lld new_count=%u",
             source.c_str(), (long long)(esp_timer_get_time() / 1000), (unsigned)items.size());
    for (const auto& item : items) {
        std::string key = item.id.empty() ? (source + ":t:" + item.text) : SeenKey(source, item.id);
        if (IsSeenLocked(key)) {
            continue;
        }
        MarkSeenLocked(key);
        if (g_pending.size() < kMaxPending) {
            g_pending.push_back({item.source, item.id, item.text, item.publish_ms});
        } else {
            ESP_LOGW(kTag, "[WEB3_METRIC] drop reason=pending_full src=%s", source.c_str());
        }
    }
    g_cache[source] = std::move(items);
    // 缓存到 NVS，重启后立即可用（seen 不落盘，保证启动后只播新消息）
    cJSON* root = cJSON_CreateObject();
    for (const auto& src : kSources) {
        auto it = g_cache.find(src);
        if (it == g_cache.end()) continue;
        cJSON* arr = cJSON_CreateArray();
        for (const auto& item : it->second) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "source", item.source.c_str());
            cJSON_AddStringToObject(o, "id", item.id.c_str());
            cJSON_AddStringToObject(o, "text", item.text.c_str());
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(root, src, arr);
    }
    char* text = cJSON_PrintUnformatted(root);
    if (text != nullptr) {
        web3::NvsSet(kCacheKey, text);
        cJSON_free(text);
    }
    cJSON_Delete(root);
}

void LoadCfgLocked() {
    if (g_cfg_loaded) {
        return;
    }
    g_cfg_loaded = true;
    g_cfg = web3::NewsBroadcastConfig();

    // 加载新闻缓存，让屏幕/管理页重启后立刻有数据
    std::string cached = web3::NvsGet(kCacheKey, 4096);
    if (!cached.empty()) {
        cJSON* root = cJSON_Parse(cached.c_str());
        if (root != nullptr) {
            for (const char* src : kSources) {
                cJSON* arr = cJSON_GetObjectItem(root, src);
                if (!cJSON_IsArray(arr)) continue;
                std::vector<Item> items;
                for (cJSON* e = arr->child; e != nullptr && items.size() < kMaxItemsPerSource; e = e->next) {
                    Item it;
                    it.source = JsonString(e, "source");
                    it.id = JsonString(e, "id");
                    it.text = JsonString(e, "text");
                    if (!it.text.empty()) items.push_back(it);
                }
                if (!items.empty()) g_cache[src] = std::move(items);
            }
            cJSON_Delete(root);
        }
    }

    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }
    char* buf = nullptr;
    size_t len = 0;
    if (nvs_get_str(handle, kCfgKey, nullptr, &len) != ESP_OK || len == 0 || len > 512) {
        nvs_close(handle);
        return;
    }
    buf = static_cast<char*>(malloc(len));
    if (buf == nullptr) {
        nvs_close(handle);
        return;
    }
    esp_err_t err = nvs_get_str(handle, kCfgKey, buf, &len);
    nvs_close(handle);
    if (err != ESP_OK) {
        free(buf);
        return;
    }
    cJSON* root = cJSON_Parse(buf);
    free(buf);
    if (root == nullptr) {
        return;
    }
    cJSON* realtime = cJSON_GetObjectItem(root, "realtime_enabled");
    cJSON* poll = cJSON_GetObjectItem(root, "poll_sec");
    cJSON* digest = cJSON_GetObjectItem(root, "digest_enabled");
    cJSON* digest_min = cJSON_GetObjectItem(root, "digest_min");
    cJSON* voice = cJSON_GetObjectItem(root, "voice");
    cJSON* speed = cJSON_GetObjectItem(root, "speed");
    if (cJSON_IsBool(realtime)) g_cfg.realtime_enabled = cJSON_IsTrue(realtime);
    if (cJSON_IsNumber(poll)) g_cfg.poll_sec = poll->valueint;
    if (cJSON_IsBool(digest)) g_cfg.digest_enabled = cJSON_IsTrue(digest);
    if (cJSON_IsNumber(digest_min)) g_cfg.digest_min = digest_min->valueint;
    if (cJSON_IsString(voice) && voice->valuestring[0] != '\0') g_cfg.voice = voice->valuestring;
    if (cJSON_IsNumber(speed)) g_cfg.speed = speed->valueint;
    cJSON_Delete(root);

    if (g_cfg.poll_sec < 60) g_cfg.poll_sec = 60;
    if (g_cfg.poll_sec > 3600) g_cfg.poll_sec = 3600;
    if (g_cfg.digest_min < 5) g_cfg.digest_min = 5;
    if (g_cfg.digest_min > 720) g_cfg.digest_min = 720;
    if (g_cfg.speed < -50) g_cfg.speed = -50;
    if (g_cfg.speed > 50) g_cfg.speed = 50;
    if (g_cfg.voice.empty() || g_cfg.voice.size() > 64) g_cfg.voice = "zh-CN-XiaoxiaoNeural";
}

}  // namespace

namespace web3 {

bool RefreshNews() {
    // 金色财经：添加完整浏览器头部防 403/400
    std::vector<std::pair<std::string, std::string>> jinse_headers = {
        {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"},
        {"Accept", "application/json, text/plain, */*"},
        {"Accept-Language", "zh-CN,zh;q=0.9,en;q=0.8"},
        {"Referer", "https://www.jinse.com/"},
        {"Origin", "https://www.jinse.com"}
    };
    std::string body;
    // 增量游标：用上次 top_id 请求，只拉新快讯；首次用 0 拉全量
    std::string cursor = NvsGet(kNvsJinseCursorKey, 32);
    if (cursor.empty() || cursor.size() > 20) cursor = "0";
    std::string jinse_url = "https://api.jinse.com.cn/noah/v2/lives?limit=10&reading=false&source=web&flag=up&id=" + cursor + "&category=0";
    if (HttpRequestWithHeaders(jinse_url, "", body, jinse_headers)) {
        int news_count = 0;
        std::string top_id = ParseJinseTopId(body, news_count);
        Store("金色财经", ParseJinse(body));
        if (!top_id.empty()) {
            NvsSet(kNvsJinseCursorKey, top_id);  // 保存游标供下次增量拉取
            ESP_LOGI(kTag, "[WEB3_METRIC] fetch src=golden cursor=%s top_id=%s news=%d",
                     cursor.c_str(), top_id.c_str(), news_count);
        }
    }
    body.clear();
    // Odaily：添加完整浏览器头部
    std::vector<std::pair<std::string, std::string>> odaily_headers = {
        {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"},
        {"Accept", "application/json, text/plain, */*"},
        {"Accept-Language", "zh-CN,zh;q=0.9,en;q=0.8"},
        {"Referer", "https://www.odaily.news/"},
        {"Origin", "https://www.odaily.news"}
    };
    body.clear();
    // 官方 REST API：根据界面语言选择 lang，返回标题+正文
    std::string odaily_lang = (web3::LangCode() && std::string(web3::LangCode()) == "en") ? "en" : "zh-cn";
    std::string odaily_url = "https://api.odaily.news/api/v1/newsflash?page=1&size=10&lang=" + odaily_lang;
    if (HttpRequestWithHeaders(odaily_url, "", body, odaily_headers)) {
        Store("Odaily", ParseOdaily(body));
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    bool any = !g_cache.empty();
    if (!any) {
        ESP_LOGW(kTag, "no news source available");
    }
    return any;
}

std::string NewsJson() {
    std::vector<Item> items;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const char* source : kSources) {
            auto it = g_cache.find(source);
            if (it == g_cache.end()) {
                continue;
            }
            for (const auto& item : it->second) {
                items.push_back(item);
                if (items.size() >= kMaxItemsPerSource) {
                    break;
                }
            }
            if (items.size() >= kMaxItemsPerSource) {
                break;
            }
        }
    }

    cJSON* root = cJSON_CreateArray();
    for (const auto& item : items) {
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "source", item.source.c_str());
        cJSON_AddStringToObject(obj, "text", item.text.c_str());
        cJSON_AddItemToArray(root, obj);
    }
    char* text = cJSON_PrintUnformatted(root);
    std::string json = text != nullptr ? text : "[]";
    cJSON_free(text);
    cJSON_Delete(root);
    return json;
}

std::string MarketBriefJson() {
    return NewsJson();
}

std::vector<NewsItem> ConsumePendingNews() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<NewsItem> out = std::move(g_pending);
    g_pending.clear();
    return out;
}

std::string BuildNewsDigest(const std::vector<NewsItem>& items, size_t max_items) {
    std::string out;
    size_t count = 0;
    for (const auto& item : items) {
        if (count >= max_items) {
            break;
        }
        std::string line = item.source + "：" + item.text;
        if (!out.empty()) {
            out += "。";
        }
        out += line;
        count++;
    }
    if (items.size() > count) {
        char more[32];
        snprintf(more, sizeof(more), "。还有%u条", (unsigned)(items.size() - count));
        out += more;
    }
    return out;
}

NewsBroadcastConfig GetNewsBroadcastConfig() {
    std::lock_guard<std::mutex> lock(g_mutex);
    LoadCfgLocked();
    return g_cfg;
}

bool SaveNewsBroadcastConfig(const NewsBroadcastConfig& cfg) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cfg = cfg;
    if (g_cfg.poll_sec < 60) g_cfg.poll_sec = 60;
    if (g_cfg.poll_sec > 3600) g_cfg.poll_sec = 3600;
    if (g_cfg.digest_min < 5) g_cfg.digest_min = 5;
    if (g_cfg.digest_min > 720) g_cfg.digest_min = 720;
    if (g_cfg.speed < -50) g_cfg.speed = -50;
    if (g_cfg.speed > 50) g_cfg.speed = 50;
    if (g_cfg.voice.empty() || g_cfg.voice.size() > 64) g_cfg.voice = "zh-CN-XiaoxiaoNeural";
    g_cfg_loaded = true;

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "realtime_enabled", g_cfg.realtime_enabled);
    cJSON_AddNumberToObject(root, "poll_sec", g_cfg.poll_sec);
    cJSON_AddBoolToObject(root, "digest_enabled", g_cfg.digest_enabled);
    cJSON_AddNumberToObject(root, "digest_min", g_cfg.digest_min);
    cJSON_AddStringToObject(root, "voice", g_cfg.voice.c_str());
    cJSON_AddNumberToObject(root, "speed", g_cfg.speed);
    char* text = cJSON_PrintUnformatted(root);
    std::string json = text != nullptr ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(root);

    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_str(handle, kCfgKey, json.c_str());
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err == ESP_OK;
}

bool SetNewsBroadcastConfig(const NewsBroadcastConfig& cfg, std::string& err) {
    if (cfg.poll_sec < 60 || cfg.poll_sec > 3600) {
        err = "轮询间隔需在 60-3600 秒";
        return false;
    }
    if (cfg.digest_min < 5 || cfg.digest_min > 720) {
        err = "汇总间隔需在 5-720 分钟";
        return false;
    }
    if (cfg.speed < -50 || cfg.speed > 50) {
        err = "语速需在 -50 到 50";
        return false;
    }
    if (cfg.voice.empty() || cfg.voice.size() > 64) {
        err = "音色无效";
        return false;
    }
    for (char c : cfg.voice) {
        if (!(isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) {
            err = "音色含非法字符";
            return false;
        }
    }
    if (!SaveNewsBroadcastConfig(cfg)) {
        err = "保存失败";
        return false;
    }
    RequestRefresh();
    return true;
}

void SetNewsSpeaker(std::function<void(const std::string& text, bool high_priority, int64_t publish_ms)> cb) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_speaker = std::move(cb);
}

bool SynthesizeNewsSpeech(const std::string& text, std::string& ogg, std::string& err) {
    NewsBroadcastConfig cfg = GetNewsBroadcastConfig();
    return TtsSynthesizeOgg(text, cfg.voice, cfg.speed, ogg, err);
}

void NotifyNewsText(const std::string& text, bool high_priority, int64_t publish_ms) {
    std::function<void(const std::string&, bool, int64_t)> cb;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        cb = g_speaker;
    }
    if (cb && !text.empty()) {
        cb(text, high_priority, publish_ms);
    }
}

}  // namespace web3
