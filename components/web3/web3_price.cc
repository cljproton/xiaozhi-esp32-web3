#include "web3_internal.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <time.h>
#include <sys/time.h>

namespace {

constexpr const char* kTag = "web3_price";
constexpr const char* kNvsNamespace = "web3";
constexpr const char* kNvsFiatKey = "fiat";
constexpr const char* kNvsHistKey = "p_hist";
constexpr const char* kNvsQuoteKey = "p_cur";
constexpr const char* kDefaultFiat = "usd";
constexpr size_t kMaxHistPerCoin = 42;   // 7 天 * 每 4 小时
constexpr int64_t kSampleIntervalUs = (int64_t)4 * 3600 * 1000000;

struct Quote {
    double price = 0;
    double change = 0;
    bool has_change = false;
};

struct Sample {
    uint32_t ts = 0;      // unix seconds
    int32_t cents = 0;    // USD cents * 100? no: store price in 1e-4 USD units as int32
};

struct FeedPreset {
    const char* coin;     // coingecko id used internally
    const char* symbol;
    const char* feed;     // Ethereum mainnet Chainlink aggregator
    uint8_t decimals;     // feed decimals (Chainlink USD feeds are 8)
};

// Ethereum mainnet Chainlink USD feeds (official registry)
const FeedPreset kFeeds[] = {
    {"bitcoin", "BTC", "0xF4030086522a5bEEa4988F8cA5B36dbC97BeE88c", 8},
    {"ethereum", "ETH", "0x5f4eC3Df9cbd43714FE2740f5E3616155c5b8419", 8},
    {"binancecoin", "BNB", "0x14e613AC84a31f709eadbdF89C6CC390fDc9540A", 8},
    {"solana", "SOL", "0x4ffC43a60e009B551865A93d232E33Fce9f01507", 8},
    {"tether", "USDT", "0x3E7d1eAB13ad0104d2750B8863b489D65364e32D", 8},
    {"usd-coin", "USDC", "0x8fFfFfd4AfB6115b954Bd326cbe7B4BA576818f6", 8},
};

// 备用 Ethereum RPC（公开免 key）；按顺序尝试
const char* const kEthRpcFallbacks[] = {
    "https://ethereum-rpc.publicnode.com",
    "https://eth.drpc.org",
    "https://eth.meowrpc.com",
    "https://rpc.mevblocker.io",
    "https://1rpc.io/eth",
    "https://eth.llamarpc.com",
};

std::mutex g_mutex;
std::map<std::string, Quote> g_quotes;
std::map<std::string, std::vector<Sample>> g_history;
std::string g_fiat;
bool g_loaded = false;
int64_t g_last_sample_us = 0;

const char* const kFiats[] = {"usd", "cny", "eur"};

bool IsFiat(const std::string& code) {
    for (const char* fiat : kFiats) {
        if (code == fiat) return true;
    }
    return false;
}

std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

const FeedPreset* FindFeed(const std::string& coin) {
    for (const auto& f : kFeeds) {
        if (coin == f.coin) return &f;
    }
    return nullptr;
}

void LoadConfig() {
    if (g_loaded) return;
    g_loaded = true;
    g_fiat = kDefaultFiat;

    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) return;
    char buf[16] = {0};
    size_t len = sizeof(buf);
    if (nvs_get_str(handle, kNvsFiatKey, buf, &len) == ESP_OK && IsFiat(buf)) g_fiat = buf;
    nvs_close(handle);
}

std::string RpcForOracle() {
    // 优先用已启用的 Ethereum RPC（用户配置）
    // 这里不直接依赖 evm 内部，只读常见默认；实际请求时也会尝试 fallback。
    // 通过 NVS rpcs blob 解析太重；用默认+fallback 列表即可。
    return kEthRpcFallbacks[0];
}

bool IsHex(const std::string& s) {
    if (s.size() < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return false;
    for (size_t i = 2; i < s.size(); i++) {
        if (!isxdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}

bool ParseI64Hex(const std::string& hex, int64_t& out) {
    if (!IsHex(hex)) return false;
    // 只取低 63 位，足够价格使用
    std::string h = hex.substr(2);
    if (h.empty()) return false;
    // 过长截取后 16 位
    if (h.size() > 16) h = h.substr(h.size() - 16);
    char* end = nullptr;
    unsigned long long v = strtoull(h.c_str(), &end, 16);
    if (end == h.c_str()) return false;
    out = static_cast<int64_t>(v);
    return true;
}

bool EthCall(const std::string& rpc, const std::string& to, const std::string& data, std::string& result_hex) {
    std::string body = std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_call\",\"params\":[{\"to\":\"") +
                       to + "\",\"data\":\"" + data + "\"},\"latest\"]}";
    std::string resp;
    if (!web3::HttpPost(rpc, body, resp)) return false;
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root == nullptr) return false;
    cJSON* result = cJSON_GetObjectItem(root, "result");
    bool ok = cJSON_IsString(result) && result->valuestring && IsHex(result->valuestring);
    if (ok) result_hex = result->valuestring;
    cJSON_Delete(root);
    return ok;
}

bool ReadOraclePriceUsd(const std::string& coin, double& price_usd) {
    const FeedPreset* feed = FindFeed(coin);
    if (feed == nullptr) return false;

    // latestRoundData() selector: 0xfeaf968c
    const std::string data = "0xfeaf968c";
    std::string hex;
    bool ok = false;
    for (const char* rpc : kEthRpcFallbacks) {
        web3::AllowHost(rpc);
        if (EthCall(rpc, feed->feed, data, hex)) { ok = true; break; }
    }
    if (!ok) return false;

    // result: 0x + 5*32 bytes (roundId, answer, startedAt, updatedAt, answeredInRound)
    std::string h = hex.substr(2);
    if (h.size() < 64 * 5) return false;
    int64_t answer = 0;
    int64_t updated_at = 0;
    if (!ParseI64Hex("0x" + h.substr(64 * 1, 64), answer)) return false;
    if (!ParseI64Hex("0x" + h.substr(64 * 3, 64), updated_at)) return false;
    if (answer <= 0) return false;
    // 新鲜度：超过 2 小时视为陈旧（稳定币/主流币心跳通常 1h/24h，但 updatedAt 应较新）
    uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
    if (updated_at > 0 && now_sec > static_cast<uint32_t>(updated_at) + 7200) {
        ESP_LOGW(kTag, "oracle stale: %s updated_at=%lld", coin.c_str(), (long long)updated_at);
        // 不硬失败：有些 feed 心跳长，但仍可作为参考
    }

    double denom = 1.0;
    for (int i = 0; i < feed->decimals; i++) denom *= 10.0;
    price_usd = static_cast<double>(answer) / denom;
    return price_usd > 0;
}

double FxRate(const std::string& fiat) {
    if (fiat == "usd") return 1.0;
    // 通过链上稳定币/USD 近似：CNY/EUR 需要法币 feed；这里先用简单静态兜底不可取。
    // MVP：仅 USD 完全准确；CNY/EUR 先用内置近似? 不。用 Chainlink forex feed 更稳。
    // Ethereum mainnet: EUR/USD 0xb49f677943BC038e9857d61E7d053CaA2C1734C1 (8)
    // CNY/USD 0xeF8A4aF35cd47424672E3C590aBD37FBB7A7759a (8)
    const char* feed = nullptr;
    if (fiat == "eur") feed = "0xb49f677943BC038e9857d61E7d053CaA2C1734C1"; // EUR/USD
    if (fiat == "cny") feed = "0xeF8A4aF35cd47424672E3C590aBD37FBB7A7759a"; // CNY/USD
    if (feed == nullptr) return 0.0;

    std::string hex;
    bool ok = false;
    for (const char* rpc : kEthRpcFallbacks) {
        web3::AllowHost(rpc);
        if (EthCall(rpc, feed, "0xfeaf968c", hex)) { ok = true; break; }
    }
    if (!ok || hex.size() < 2 + 64 * 5) return 0.0;
    std::string h = hex.substr(2);
    int64_t answer = 0;
    if (!ParseI64Hex("0x" + h.substr(64 * 1, 64), answer) || answer <= 0) return 0.0;
    double usd_per_unit = static_cast<double>(answer) / 100000000.0; // 8 decimals
    if (fiat == "eur") {
        // EUR/USD = usd per eur, so 1 USD = 1/usd_per_unit EUR? wait:
        // EUR/USD feed gives USD per 1 EUR.
        return usd_per_unit; // 1 EUR = x USD => price_usd / ? 
    }
    if (fiat == "cny") {
        // CNY/USD gives USD per 1 CNY
        return usd_per_unit;
    }
    return 0.0;
}

double UsdToFiat(double usd, const std::string& fiat) {
    if (fiat == "usd") return usd;
    // EUR/USD: 1 EUR = r USD => USD value / r = EUR
    // CNY/USD: 1 CNY = r USD => USD value / r = CNY
    double r = FxRate(fiat);
    if (r <= 0) return 0.0;
    return usd / r;
}

void LoadHistory() {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) return;
    size_t len = 0;
    if (nvs_get_blob(handle, kNvsHistKey, nullptr, &len) != ESP_OK || len == 0 || len > 8192) {
        nvs_close(handle);
        return;
    }
    std::vector<uint8_t> buf(len);
    if (nvs_get_blob(handle, kNvsHistKey, buf.data(), &len) != ESP_OK) {
        nvs_close(handle);
        return;
    }
    nvs_close(handle);

    // 格式: [name_len:u8][name][count:u8][(ts:u32,price_e4:i32)*count]...
    size_t i = 0;
    while (i + 2 <= buf.size()) {
        uint8_t name_len = buf[i++];
        if (name_len == 0 || i + name_len + 1 > buf.size()) break;
        std::string name(reinterpret_cast<char*>(&buf[i]), name_len);
        i += name_len;
        uint8_t count = buf[i++];
        if (i + static_cast<size_t>(count) * 8 > buf.size()) break;
        std::vector<Sample> samples;
        for (uint8_t k = 0; k < count; k++) {
            Sample s;
            memcpy(&s.ts, &buf[i], 4); i += 4;
            memcpy(&s.cents, &buf[i], 4); i += 4;
            if (s.ts > 0) samples.push_back(s);
        }
        g_history[name] = std::move(samples);
    }
}

void SaveHistory() {
    std::vector<uint8_t> buf;
    for (const auto& it : g_history) {
        if (it.first.empty() || it.first.size() > 24 || it.second.empty()) continue;
        size_t count = it.second.size();
        if (count > kMaxHistPerCoin) count = kMaxHistPerCoin;
        size_t start = it.second.size() - count;
        buf.push_back(static_cast<uint8_t>(it.first.size()));
        buf.insert(buf.end(), it.first.begin(), it.first.end());
        buf.push_back(static_cast<uint8_t>(count));
        for (size_t k = start; k < it.second.size(); k++) {
            const auto& s = it.second[k];
            uint8_t tmp[8];
            memcpy(tmp, &s.ts, 4);
            memcpy(tmp + 4, &s.cents, 4);
            buf.insert(buf.end(), tmp, tmp + 8);
        }
    }
    if (buf.empty()) return;
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) return;
    esp_err_t err = nvs_set_blob(handle, kNvsHistKey, buf.data(), buf.size());
    if (err == ESP_OK) err = nvs_commit(handle);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "save history failed: %s len=%u", esp_err_to_name(err), (unsigned)buf.size());
    }
    nvs_close(handle);
}

void RecordSample(const std::string& coin, double price_usd) {
    uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
    if (now_sec < 1700000000U) return; // 时间未同步
    auto& v = g_history[coin];
    if (!v.empty() && now_sec - v.back().ts < 4 * 3600) {
        // 4 小时内更新最后一个点
        v.back().ts = now_sec;
        v.back().cents = static_cast<int32_t>(price_usd * 10000.0);
        return;
    }
    Sample s;
    s.ts = now_sec;
    s.cents = static_cast<int32_t>(price_usd * 10000.0);
    v.push_back(s);
    if (v.size() > kMaxHistPerCoin) {
        v.erase(v.begin(), v.begin() + (v.size() - kMaxHistPerCoin));
    }
}

double Calc24hChange(const std::string& coin, double now_usd) {
    uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
    if (now_sec < 1700000000U) return 0.0;
    auto it = g_history.find(coin);
    if (it == g_history.end() || it->second.empty()) return 0.0;
    uint32_t target = now_sec - 24 * 3600;
    const Sample* best = nullptr;
    for (const auto& s : it->second) {
        if (s.ts <= target) best = &s;
    }
    if (best == nullptr || best->cents <= 0) return 0.0;
    double old = static_cast<double>(best->cents) / 10000.0;
    if (old <= 0) return 0.0;
    return (now_usd - old) / old * 100.0;
}

}  // namespace

namespace web3 {

const char* FiatCode() {
    LoadConfig();
    return g_fiat.c_str();
}

const char* FiatSymbol() {
    LoadConfig();
    if (g_fiat == "cny") return "¥";
    if (g_fiat == "eur") return "€";
    return "$";
}

const char* PriceSource() { return "oracle"; }
std::string CoinGeckoBaseUrl() { return ""; }

bool SetPriceSource(const std::string& /*source*/, const std::string& /*cg_base*/, std::string& /*err*/) {
    return true; // 已切换为链上预言机，保留接口兼容
}

bool SetFiat(const std::string& code, std::string& err) {
    std::string lower = Lower(code);
    if (!IsFiat(lower)) {
        err = "法币只支持 CNY / USD / EUR";
        return false;
    }
    LoadConfig();
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        err = "NVS 打开失败";
        return false;
    }
    esp_err_t result = nvs_set_str(handle, kNvsFiatKey, lower.c_str());
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result != ESP_OK) {
        err = "保存失败（NVS 空间不足）";
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_fiat = lower;
    g_quotes.clear(); // 法币变了，旧价格不能继续显示
    return true;
}

bool PriceOf(const std::string& coin, double& price, double& change) {
    if (coin.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::string blob = NvsGet(kNvsQuoteKey, 1024);
        cJSON* root = cJSON_Parse(blob.c_str());
        if (root != nullptr) {
            for (cJSON* e = root->child; e != nullptr; e = e->next) {
                cJSON* p = cJSON_GetObjectItem(e, "p");
                cJSON* c = cJSON_GetObjectItem(e, "c");
                if (cJSON_IsNumber(p)) {
                    Quote q;
                    q.price = p->valuedouble;
                    if (cJSON_IsNumber(c)) q.change = c->valuedouble;
                    g_quotes[e->string] = q;
                }
            }
            cJSON_Delete(root);
        }
    }
    auto it = g_quotes.find(coin);
    if (it == g_quotes.end()) return false;
    price = it->second.price;
    change = it->second.change;
    return true;
}

bool Has24hHistory(const std::string& coin) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_history.find(coin);
    if (it == g_history.end()) return false;
    uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
    if (now_sec < 1700000000U) return false;
    uint32_t target = now_sec - 24 * 3600;
    for (const auto& s : it->second) {
        if (s.ts <= target && s.cents > 0) return true;
    }
    return false;
}

std::vector<double> PriceHistory7d(const std::string& coin) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<double> out;
    auto it = g_history.find(coin);
    if (it == g_history.end()) return out;
    out.reserve(it->second.size());
    for (const auto& s : it->second) {
        if (s.cents > 0) out.push_back(static_cast<double>(s.cents) / 10000.0);
    }
    return out;
}

bool PreloadPriceHistory() {
    std::vector<std::string> ids = CollectCoinIds();
    if (ids.empty()) return true;
    
    std::string list;
    for (const auto& id : ids) {
        if (!list.empty()) list += ",";
        list += id;
    }
    
    std::string url = CoinGeckoBaseUrl() + "/api/v3/coins/markets?vs_currency=usd&ids=" + list + "&order=market_cap_desc&per_page=250&page=1&sparkline=true&price_change_percentage=7d";
    std::string body;
    if (!HttpGet(url, body)) {
        return false;
    }
    
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return false;
    
    std::lock_guard<std::mutex> lock(g_mutex);
    for (cJSON* item = root->child; item != nullptr; item = item->next) {
        cJSON* id = cJSON_GetObjectItem(item, "id");
        cJSON* sparkline = cJSON_GetObjectItem(item, "sparkline_in_7d");
        if (!cJSON_IsString(id) || !cJSON_IsObject(sparkline)) continue;
        
        cJSON* prices = cJSON_GetObjectItem(sparkline, "price");
        if (!cJSON_IsArray(prices)) continue;
        
        std::vector<Sample> samples;
        int total = cJSON_GetArraySize(prices);
        int step = total > 42 ? total / 42 : 1;
        uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
        if (now_sec < 1700000000U) {
            now_sec = 1700000000U;
        }
        
        for (int i = 0; i < total; i += step) {
            cJSON* price_item = cJSON_GetArrayItem(prices, i);
            if (!cJSON_IsNumber(price_item)) continue;
            Sample s;
            s.ts = now_sec - 7 * 24 * 3600 + (uint32_t)((i * 7.0 * 24 * 3600) / total);
            s.cents = static_cast<int32_t>(price_item->valuedouble * 10000.0);
            if (s.cents > 0) samples.push_back(s);
        }
        
        if (!samples.empty()) {
            g_history[id->valuestring] = std::move(samples);
        }
    }
    cJSON_Delete(root);
    return !g_history.empty();
}

bool RefreshPrices() {
    LoadConfig();
    std::vector<std::string> ids = CollectCoinIds();
    if (ids.empty()) return true;

    // 先加载历史（一次）
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_history.empty()) {
            // 解锁后加载再锁回？简单起见：标记
        }
    }
    // 加载历史（不持锁做 NVS）
    static bool hist_loaded = false;
    if (!hist_loaded) {
        std::map<std::string, std::vector<Sample>> h;
        {
            // LoadHistory uses g_history directly; call under lock
            std::lock_guard<std::mutex> lock(g_mutex);
            LoadHistory();
        }
        hist_loaded = true;
    }

    std::string fiat;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        fiat = g_fiat;
    }

    std::map<std::string, Quote> fresh;
    bool any = false;
    for (const auto& id : ids) {
        const FeedPreset* feed = FindFeed(id);
        if (feed == nullptr) continue; // 无预置预言机
        double usd = 0;
        if (!ReadOraclePriceUsd(id, usd)) continue;
        double p = (fiat == "usd") ? usd : UsdToFiat(usd, fiat);
        if (p <= 0 && fiat != "usd") continue;
        if (p <= 0) continue;

        Quote q;
        q.price = p;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            RecordSample(id, usd); // 历史统一按 USD 存
            q.change = Calc24hChange(id, usd);
            q.has_change = (q.change != 0.0); // 可能真是0，但也接受
            // 更准确：看是否有24h前样本
            auto it = g_history.find(id);
            if (it != g_history.end()) {
                uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
                uint32_t target = now_sec - 24 * 3600;
                q.has_change = false;
                for (const auto& s : it->second) {
                    if (s.ts <= target && s.cents > 0) { q.has_change = true; break; }
                }
            }
        }
        fresh[id] = q;
        any = true;
        ESP_LOGI(kTag, "oracle %s = %.4f USD (fiat=%.4f chg=%.2f%%)", id.c_str(), usd, p, q.change);
    }

    if (!any) {
        ESP_LOGW(kTag, "预言机价格无更新，保留旧值");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& it : fresh) g_quotes[it.first] = it.second;
        cJSON* root = cJSON_CreateObject();
        for (const auto& it : g_quotes) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "p", it.second.price);
            cJSON_AddNumberToObject(o, "c", it.second.change);
            cJSON_AddItemToObject(root, it.first.c_str(), o);
        }
        char* text = cJSON_PrintUnformatted(root);
        if (text != nullptr) { NvsSet(kNvsQuoteKey, text); cJSON_free(text); }
        cJSON_Delete(root);
    }

    // 持久化历史（节流）
    int64_t now_us = esp_timer_get_time();
    if (now_us - g_last_sample_us > kSampleIntervalUs || g_last_sample_us == 0) {
        g_last_sample_us = now_us;
        std::lock_guard<std::mutex> lock(g_mutex);
        SaveHistory();
    }
    return true;
}

}  // namespace web3
