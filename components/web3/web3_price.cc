#include "web3_internal.h"
#include "web3_utils.h"
#include "web3_http_pool.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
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
    // 其它链的预置代币复用以太坊主网同名资产的价格（同一资产跨链同价）
    {"dai", "DAI", "0xAed0c38402a5d19df6E4c03F4E2DceD6e29c1ee9", 8},
    {"weth", "WETH", "0x5f4eC3Df9cbd43714FE2740f5E3616155c5b8419", 8},
    {"chainlink", "LINK", "0x2c1d072e956AFFC0D435Cb7AC38EF18d24d9127c", 8},
    {"uniswap", "UNI", "0x553303d460EE0afB37EdFf9bE42922D8FF63220e", 8},
    {"aave", "AAVE", "0x547a514d5e3769680Ce22B2361c10Ea13619e8a9", 8},
    {"arbitrum", "ARB", "0x31697852a68433DbCc2Ff612c516d69E3D9bd08F", 8},
    {"matic-network", "MATIC", "0x7bAC85A8a13A4BcD8abb3eB7d6b4d632c5a57676", 8},
    {"staked-ether", "STETH", "0xCfE54B5cD566aB89272946F602D76Ea879CAb4a8", 8},
};

// 备用 Ethereum RPC（公开免 key）；按顺序尝试
// 优先级：publicnode(批量) > cloudflare(全球Anycast) > drpc/llamarpc/1rpc/mevblocker/meowrpc/alchemy-demo
const char* const kEthRpcFallbacks[] = {
    "https://ethereum-rpc.publicnode.com",      // 主用：批量请求稳定
    "https://cloudflare-eth.com",               // Cloudflare全球Anycast，极稳
    "https://eth.drpc.org",                     // drpc，支持HTTP/2
    "https://eth.llamarpc.com",                 // LlamaRPC，免费无限制
    "https://1rpc.io/eth",                      // 1RPC 隐私优先
    "https://rpc.mevblocker.io",                // MEV保护
    "https://eth.meowrpc.com",                  // 备用
    "https://eth-mainnet.g.alchemy.com/v2/demo", // Alchemy Demo（有限额）
    "https://rpc.ankr.com/eth",                 // Ankr RPC
    "https://ethereum.publicnode.com",          // PublicNode 备用
    "https://eth.rpc.blxrbdn.com",              // bloXroute
    "https://eth.rpc.blxrbdn.com",              // bloXroute 备用
};

// Chainlink Feed Registry（Ethereum 主网）：getFeed(base, quote) -> feed 地址
constexpr const char* kFeedRegistry = "0x47Fb2585D2C56Fe188D0E6ec628a38b74fCeeeDf";
// USD quote 用 USDC
constexpr const char* kQuoteUsdc = "0xA0b86991c6218b36c1d19D4a2e9Eb0cE3606eB48";
constexpr const char* kGetFeedSelector = "0x141c3596";    // getFeed(address,address)
constexpr const char* kLatestRoundSelector = "0xfeaf968c";  // latestRoundData()
constexpr const char* kGetRoundSelector = "0x9a6fc8f5";     // getRoundData(uint80)
constexpr const char* kNvsFeedPrefix = "feed_";

std::mutex g_mutex;
std::map<std::string, Quote> g_quotes;
std::map<std::string, std::vector<Sample>> g_history;
std::string g_fiat;
bool g_loaded = false;
int64_t g_last_sample_us = 0;

const char* const kFiats[] = {"usd", "cny", "eur"};

void RecordSampleAt(const std::string& coin, uint32_t ts, double price_usd);

bool IsFiat(const std::string& code) {
    for (const char* fiat : kFiats) {
        if (code == fiat) return true;
    }
    return false;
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







// RPC 请求头部配置
struct RpcHeaderPair { const char* key; const char* value; };
static const struct RpcHeaderPair kRpcHeadersArr[] = {
    {"Content-Type", "application/json"},
    {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36"},
    {"Accept", "application/json"}
    // 不请求 gzip 压缩，避免响应被压缩导致解析失败
};

bool EthCall(const std::string& rpc, const std::string& to, const std::string& data, std::string& result_hex) {
    constexpr int MAX_RETRIES = 3;
    for (int attempt = 0; attempt < MAX_RETRIES; ++attempt) {
                std::string body = R"({"jsonrpc":"2.0","id":1,"method":"eth_call","params":[{"to":")" + to + R"(","data":")" + data + R"("},"latest"}]})";
        std::string resp;
        // 使用带头部的请求，添加完整浏览器头部防 403/429
        // 使用全局静态数组避免重复定义
        std::vector<std::pair<std::string, std::string>> rpc_headers;
        for (const auto& h : kRpcHeadersArr) {
            rpc_headers.emplace_back(h.key, h.value);
        }
        ESP_LOGD(kTag, "EthCall request to %s: %s", rpc.c_str(), body.c_str());
        if (!web3::HttpRequestWithHeaders(rpc, body, resp, rpc_headers, 15000)) {
            if (attempt < MAX_RETRIES - 1) {
                vTaskDelay(pdMS_TO_TICKS(1000 * (attempt + 1)));
                continue;
            }
            return false;
        }
        cJSON* root = cJSON_Parse(resp.c_str());
        if (root == nullptr) {
            ESP_LOGW(kTag, "EthCall: JSON parse failed for %s, resp: %.200s", rpc.c_str(), resp.c_str());
            if (attempt < MAX_RETRIES - 1) {
                vTaskDelay(pdMS_TO_TICKS(1000 * (attempt + 1)));
                continue;
            }
            return false;
        }
        cJSON* result = cJSON_GetObjectItem(root, "result");
        bool ok = cJSON_IsString(result) && result->valuestring && IsHex(result->valuestring);
        if (ok) result_hex = result->valuestring;
        cJSON_Delete(root);
        if (ok) return true;
        ESP_LOGW(kTag, "EthCall: no result for %s, resp: %.100s", rpc.c_str(), resp.c_str());
        if (attempt < MAX_RETRIES - 1) {
            vTaskDelay(pdMS_TO_TICKS(1000 * (attempt + 1)));
        }
    }
    return false;
}
bool EthCallFirstRpc(const std::string& to, const std::string& data, std::string& result_hex) {
    for (const char* rpc : kEthRpcFallbacks) {
        web3::AllowHost(rpc);
        if (EthCall(rpc, to, data, result_hex)) return true;
    }
    return false;
}

bool IsContractAddress(const std::string& s) {
    return s.size() == 42 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
}

// 通过 Chainlink Feed Registry 按代币合约地址自动发现 feed（结果缓存到 NVS）
bool QueryFeedRegistry(const std::string& token_addr, std::string& feed_addr) {
    std::string key = std::string(kNvsFeedPrefix) + token_addr;
    std::string cached = web3::NvsGet(key.c_str(), 128);
    if (cached.size() == 42) {
        feed_addr = cached;
        return true;
    }

    std::string base = token_addr.substr(2);
    std::string quote = std::string(kQuoteUsdc).substr(2);
    while (base.size() < 64) base = "0" + base;
    while (quote.size() < 64) quote = "0" + quote;
    std::string hex;
    if (!EthCallFirstRpc(kFeedRegistry, std::string(kGetFeedSelector) + base + quote, hex)) return false;
    if (hex.size() < 2 + 64) return false;

    std::string h = hex.substr(2);
    std::string feed = "0x" + h.substr(h.size() - 40);
    if (feed == "0x0000000000000000000000000000000000000000") {
        ESP_LOGW(kTag, "registry: no feed for %s", token_addr.c_str());
        return false;
    }
    web3::NvsSet(key.c_str(), feed);
    ESP_LOGI(kTag, "registry: %s -> %s", token_addr.c_str(), feed.c_str());
    feed_addr = feed;
    return true;
}

// Registry 已停更，这些常见代币的官方 feed 需要内置
struct TokenFeed {
    const char* token;
    const char* feed;
    uint8_t decimals;
};

const TokenFeed kTokenFeeds[] = {
    {"0xae7ab96520de3a18e5e111b5eaab095312d7fe84", "0xCfE54B5cD566aB89272946F602D76Ea879CAb4a8", 8},  // stETH
    {"0x7f39c581f595b53c5cb19bd0b3f8da6c935e2ca0", "0x164b276057258d81941e97B0a900D4C7B358bCe0", 8},  // wstETH
    {"0x514910771af9ca656af840dff83e8264ecf986ca", "0x2c1d072e956AFFC0D435Cb7AC38EF18d24d9127c", 8},  // LINK
    {"0x1f9840a85d5af5bf1d1762f925bdaddc4201f984", "0x553303d460EE0afB37EdFf9bE42922D8FF63220e", 8},  // UNI
    {"0x7fc66500c84a76ad7e9c93437bfc5ac33e2ddae9", "0x547a514d5e3769680Ce22B2361c61015B770fB2A", 8},  // AAVE
    {"0x6b175474e89094c44da98b954eedeac495271d0f", "0xAed0c38402a5d19df6E4c03F4E2DceD6e29c1ee9", 8},  // DAI
    {"0x4c9edd5852cd905f086c759e8383e09bff1e68b3", "0xa569d910839Ae8865Da8F8e70FfFb0cBA869F961", 8},  // USDe
    {"0xd533a949740bb3306d119cc777fa900ba034cd52", "0xCd627aA160A6fA45Eb793D19Ef54f5062F20f33f", 8},  // CRV
    {"0x9f8f72aa9304c8b593d555f12ef6589cc3a579a2", "0xec1D1B3b0443256cc3860e24a46F108e699484Aa", 8},  // MKR
    {"0xc18360217d8f7ab5e7c516566761ea12ce7f9d72", "0x5C00128d4d1c2F4f652C267d7bcdD7aC99C16E16", 8},  // ENS
    {"0x7d1afa7b718fb893db30a3abc0cfc608aacfebb0", "0x7bAC85A8a13A4BcD8abb3eB7d6b4d632c5a57676", 8},  // MATIC
};

std::string LowerHex(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

const TokenFeed* FindTokenFeed(const std::string& token) {
    std::string t = LowerHex(token);
    for (const auto& f : kTokenFeeds) {
        if (t == f.token) return &f;
    }
    return nullptr;
}

struct FeedInfo {
    std::string feed_addr;
    uint8_t decimals = 8;
    bool valid = false;
};

FeedInfo GetFeedInfo(const std::string& coin) {
    const FeedPreset* preset = FindFeed(coin);
    if (preset != nullptr) return {preset->feed, preset->decimals, true};
    // 自定义代币以合约地址作为价格 ID：先查内置表，再查 Chainlink Registry
    if (IsContractAddress(coin)) {
        const TokenFeed* tf = FindTokenFeed(coin);
        if (tf != nullptr) return {tf->feed, tf->decimals, true};
        std::string feed;
        if (QueryFeedRegistry(coin, feed)) return {feed, 8, true};
    }
    return {"", 0, false};
}

struct RoundData {
    std::string prefix;   // uint80 roundId 的高 48 个 hex 字符（phase 编码）
    int64_t seq = 0;      // 低 64 位，同 phase 内单调递增
    int64_t answer = 0;
    int64_t updated_at = 0;
};

// roundId 是 uint80（phase<<64 | round），不能用 int64 截断
bool ReadRound(const std::string& feed, const std::string& prefix, int64_t seq, int64_t& answer, int64_t& updated_at) {
    if (seq <= 0) return false;
    char rid[96];
    snprintf(rid, sizeof(rid), "%s%016llx", prefix.c_str(), static_cast<unsigned long long>(seq));
    std::string hex;
    if (!EthCallFirstRpc(feed, std::string(kGetRoundSelector) + rid, hex)) return false;
    if (hex.size() < 2 + 64 * 5) return false;
    std::string h = hex.substr(2);
    int64_t a = 0, ts = 0;
    if (!ParseI64Hex("0x" + h.substr(64, 64), a)) return false;
    if (!ParseI64Hex("0x" + h.substr(64 * 3, 64), ts)) return false;
    if (a <= 0 || ts <= 0) return false;
    answer = a;
    updated_at = ts;
    return true;
}

bool ReadLatestRound(const std::string& feed, RoundData& rd) {
    std::string hex;
    if (!EthCallFirstRpc(feed, kLatestRoundSelector, hex)) return false;
    std::string h = hex.substr(2);
    if (h.size() < 64 * 5) return false;
    RoundData r;
    std::string rid = h.substr(0, 64);
    r.prefix = rid.substr(0, 48);
    char* end = nullptr;
    r.seq = static_cast<int64_t>(strtoull(rid.substr(48).c_str(), &end, 16));
    if (end == rid.substr(48).c_str()) return false;
    if (!ParseI64Hex("0x" + h.substr(64, 64), r.answer)) return false;
    if (!ParseI64Hex("0x" + h.substr(64 * 3, 64), r.updated_at)) return false;
    if (r.answer <= 0) return false;
    rd = r;
    return true;
}

// 在 round 序列上二分：找 updatedAt <= target 的最大 round（round 越旧 seq 越小）
int64_t BinarySearchRound(const std::string& feed, const std::string& prefix, int64_t newer, int64_t older,
                          int64_t target_ts, int& budget) {
    while (newer + 1 < older && budget > 0) {
        budget--;
        int64_t mid = newer + (older - newer) / 2;
        int64_t a = 0, ts = 0;
        if (!ReadRound(feed, prefix, mid, a, ts)) return -1;
        if (ts <= target_ts) {
            older = mid;
        } else {
            newer = mid;
        }
    }
    return older;
}

// 指数回退找 target 之前的最旧 round；找不到返回 -1
int64_t FindRoundAtOrBefore(const std::string& feed, const std::string& prefix, int64_t newest, int64_t target_ts,
                            int& budget) {
    int64_t newer = newest;
    int64_t older = -1;
    uint32_t step = 1;
    while (budget > 0) {
        budget--;
        int64_t r = newer - step;
        if (r <= 0) break;
        int64_t a = 0, ts = 0;
        if (!ReadRound(feed, prefix, r, a, ts)) break;
        if (ts <= target_ts) {
            older = r;
            break;
        }
        newer = r;
        step *= 2;
        if (step > (1u << 22)) break;
    }
    if (older < 0) return -1;
    return BinarySearchRound(feed, prefix, newer, older, target_ts, budget);
}

// 用 Chainlink 历史 round 回填本地 7d 历史，避免首启后走势图/涨跌幅为空
void BackfillHistory(const std::string& coin, const std::string& feed, const RoundData& latest) {
    int budget = 32;
    int64_t now = static_cast<int64_t>(time(nullptr));
    int64_t r24 = FindRoundAtOrBefore(feed, latest.prefix, latest.seq, now - 24 * 3600, budget);
    int64_t r7d = FindRoundAtOrBefore(feed, latest.prefix, latest.seq, now - 7 * 24 * 3600, budget);

    int64_t start = r7d > 0 ? r7d : (r24 > 0 ? r24 : latest.seq);
    int64_t span = latest.seq - start;
    int64_t stride = span / 10;
    if (stride < 1) stride = 1;

    int64_t points[16];
    int n = 0;
    if (r24 > 0) points[n++] = r24;
    for (int64_t r = start; r < latest.seq && n < 14; r += stride) {
        points[n++] = r;
    }
    points[n++] = latest.seq;

    int inserted = 0;
    for (int i = 0; i < n; i++) {
        int64_t a = 0, ts = 0;
        if (!ReadRound(feed, latest.prefix, points[i], a, ts)) continue;
        std::lock_guard<std::mutex> lock(g_mutex);
        RecordSampleAt(coin, static_cast<uint32_t>(ts), static_cast<double>(a) / 1e8);
        inserted++;
    }
    ESP_LOGI(kTag, "backfill %s: %d samples (24h round %s)", coin.c_str(), inserted, r24 > 0 ? "ok" : "missing");
}

// ===== 无 Chainlink feed 的代币：链上兜底报价 =====
// 只走用户配置的 RPC，不依赖境外 HTTP 行情接口（CoinGecko/DexScreener 在某些地区不可达）

// Uniswap V3（Ethereum 主网）
constexpr const char* kUniFactory = "0x1F98431c8aD98523631AE4a59f267346ea31F984";
constexpr const char* kWeth = "0xC02aaA39b223FE8D0A0e5C4F27eAD9083C756Cc2";
constexpr const char* kGetPoolSelector = "0x1698ee82";    // getPool(address,address,uint24)
constexpr const char* kSlot0Selector = "0x3850c7bd";      // slot0()
constexpr const char* kLiquiditySelector = "0x1a686502";  // liquidity()
constexpr const char* kToken0Selector = "0x0dfe1681";     // token0()
constexpr const char* kDecimalsSelector = "0x313ce567";   // decimals()
constexpr const char* kObserveSelector = "0x883bdbfd";    // observe(uint32[])
const char* const kPoolFeeWords[] = {"000064", "0001f4", "000bb8", "002710"};  // 0.01/0.05/0.3/1%

std::string PadWord(const std::string& v) {
    std::string h = v;
    if (h.size() > 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) h = h.substr(2);
    while (h.size() < 64) h = "0" + h;
    return h;
}

std::string PadInt(unsigned long long v) {
    char buf[24];
    snprintf(buf, sizeof(buf), "%016llx", v);
    return std::string(48, '0') + buf;
}

bool WordToDouble(const std::string& hex, int word, double& v) {
    if (!IsHex(hex)) return false;
    std::string h = hex.substr(2);
    if (h.size() < static_cast<size_t>((word + 1) * 64)) return false;
    std::string w = h.substr(word * 64, 64);
    double acc = 0;
    for (int i = 0; i < 4; i++) {
        unsigned long long part = strtoull(w.substr(i * 16, 16).c_str(), nullptr, 16);
        acc = acc * 18446744073709551616.0 + static_cast<double>(part);
    }
    v = acc;
    return true;
}

double Pow10(int n) {
    double v = 1.0;
    for (int i = 0; i < (n < 0 ? -n : n); i++) v *= 10.0;
    return n < 0 ? 1.0 / v : v;
}

// 找与 WETH 配对、流动性最大的池子并缓存到 NVS
bool EnsurePool(const std::string& token, std::string& pool) {
    std::string addr = LowerHex(token);
    std::string key = std::string("pl_") + addr.substr(addr.size() - 12);  // NVS key 上限 15 字节
    std::string cached = web3::NvsGet(key.c_str(), 64);
    if (cached.size() == 42 && IsHex(cached)) {
        pool = cached;
        return true;
    }

    double best = 0;
    for (const char* fee : kPoolFeeWords) {
        std::string hex;
        if (!EthCallFirstRpc(kUniFactory, std::string(kGetPoolSelector) + PadWord(addr) + PadWord(kWeth) + PadWord(fee), hex)) {
            continue;
        }
        if (hex.size() < 42) continue;
        std::string candidate = "0x" + hex.substr(hex.size() - 40);
        if (candidate == "0x0000000000000000000000000000000000000000") continue;
        std::string lq;
        double liq = 0;
        if (!EthCallFirstRpc(candidate, kLiquiditySelector, lq) || !WordToDouble(lq, 0, liq)) continue;
        if (liq > best) {
            best = liq;
            pool = candidate;
        }
    }
    if (pool.empty()) return false;
    web3::NvsSet(key.c_str(), pool);
    ESP_LOGI(kTag, "uniswap pool %s -> %s", addr.c_str(), pool.c_str());
    return true;
}

// 池子现货价换算成「WETH / 本币」
bool PoolWethPrice(const std::string& pool, const std::string& token, double& weth_per_token) {
    std::string hex;
    if (!EthCallFirstRpc(pool, kSlot0Selector, hex)) return false;
    double sqrt_price = 0;
    if (!WordToDouble(hex, 0, sqrt_price) || sqrt_price <= 0) return false;

    std::string t0;
    if (!EthCallFirstRpc(pool, kToken0Selector, t0) || t0.size() < 42) return false;
    std::string t = LowerHex(token);
    bool is_token0 = LowerHex("0x" + t0.substr(t0.size() - 40)) == t;

    int token_dec = 18;
    std::string dec;
    int64_t d = 0;
    if (EthCallFirstRpc(token, kDecimalsSelector, dec) && ParseI64Hex(dec, d) && d >= 0 && d <= 36) {
        token_dec = static_cast<int>(d);
    }

    const double q96 = 79228162514264337593543950336.0;  // 2^96
    double ratio = sqrt_price / q96;
    double raw = ratio * ratio;  // token1(最小单位) / token0(最小单位)

    // raw = token1_raw/token0_raw；本币精度 18 位时才等于人类单位比价
    if (is_token0) {
        weth_per_token = raw * Pow10(token_dec - 18);
    } else {
        double token_per_weth = raw * Pow10(18 - token_dec);
        if (token_per_weth <= 0) return false;
        weth_per_token = 1.0 / token_per_weth;
    }
    return weth_per_token > 0;
}

// 池子 tick 累积值 -> TWAP 曲线（一次 eth_call）
bool DexHistory(const std::string& token, const std::string& pool, double eth_usd) {
    // 池子的 observation 卡片覆盖不到 7 天时 observe(604800) 会 revert，逐级缩短窗口
    static const uint32_t kSpans[] = {604800, 86400, 21600};
    const int n_points = 8;
    uint32_t secs[n_points] = {};
    std::string hex;
    bool got = false;
    for (uint32_t span : kSpans) {
        for (int i = 0; i < n_points; i++) {
            secs[i] = static_cast<uint32_t>(static_cast<uint64_t>(span) * (n_points - 1 - i) / (n_points - 1));
        }
        std::string data = std::string(kObserveSelector) + PadInt(0x20) + PadInt(n_points);
        for (int i = 0; i < n_points; i++) data += PadInt(secs[i]);
        if (EthCallFirstRpc(pool, data, hex) && IsHex(hex)) {
            got = true;
            break;
        }
    }
    if (!got) return false;

    std::string h = hex.substr(2);
    if (h.size() < 128) return false;
    size_t off = strtoul(h.substr(0, 64).c_str(), nullptr, 16) * 2;
    if (off + 64 > h.size()) return false;
    size_t cnt = strtoul(h.substr(off, 64).c_str(), nullptr, 16);
    if (cnt < 2 || cnt > 16 || off + 64 + cnt * 64 > h.size()) return false;

    std::vector<int64_t> cums;
    for (size_t i = 0; i < cnt; i++) {
        std::string w = h.substr(off + 64 + i * 64, 64);
        // int56: 取完整 56 位（跳过高 8 位 padding），正确符号扩展
        unsigned long long raw56 = strtoull(w.substr(8, 48).c_str(), nullptr, 16);
        int64_t val = (raw56 & (1ULL << 55))
            ? static_cast<int64_t>(raw56 | ~((1ULL << 56) - 1))
            : static_cast<int64_t>(raw56);
        cums.push_back(val);
    }

    std::string t0;
    if (!EthCallFirstRpc(pool, kToken0Selector, t0) || t0.size() < 42) return false;
    bool is_token0 = LowerHex("0x" + t0.substr(t0.size() - 40)) == LowerHex(token);
    int token_dec = 18;
    std::string dec;
    int64_t d = 0;
    if (EthCallFirstRpc(token, kDecimalsSelector, dec) && ParseI64Hex(dec, d) && d >= 0 && d <= 36) {
        token_dec = static_cast<int>(d);
    }

    uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
    int inserted = 0;
    for (size_t i = 0; i + 1 < cums.size(); i++) {
        int64_t dt = static_cast<int64_t>(secs[i]) - static_cast<int64_t>(secs[i + 1]);
        if (dt <= 0) continue;
        double tick = static_cast<double>(cums[i + 1] - cums[i]) / static_cast<double>(dt);
        if (tick < -887272.0 || tick > 887272.0) continue;
        double raw = exp(tick * 0.00009999500033330834);  // ln(1.0001)
        double weth_per_token = is_token0 ? raw * Pow10(token_dec - 18) : 0;
        if (!is_token0) {
            double token_per_weth = raw * Pow10(18 - token_dec);
            if (token_per_weth <= 0) continue;
            weth_per_token = 1.0 / token_per_weth;
        }
        if (weth_per_token <= 0) continue;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            RecordSampleAt(token, now_sec - secs[i + 1], weth_per_token * eth_usd);
        }
        inserted++;
    }
    ESP_LOGI(kTag, "dex history %s: %d samples", token.c_str(), inserted);
    return inserted > 0;
}

bool DexPriceUsd(const std::string& token, double& price_usd) {
    std::string pool;
    if (!EnsurePool(token, pool)) return false;
    double weth_per_token = 0;
    if (!PoolWethPrice(pool, token, weth_per_token)) return false;

    FeedInfo eth = GetFeedInfo("ethereum");
    if (!eth.valid) return false;
    RoundData eth_rd;
    if (!ReadLatestRound(eth.feed_addr, eth_rd)) return false;
    double eth_usd = static_cast<double>(eth_rd.answer) / 1e8;
    if (eth_usd <= 0) return false;

    price_usd = weth_per_token * eth_usd;
    return price_usd > 0;
}

// 每个币种每次启动最多回填一次；已有 24h 数据则跳过
void MaybeBackfill(const std::string& coin) {
    static std::set<std::string> done;
    if (done.count(coin) != 0) return;
    done.insert(coin);
    bool has_24h = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
        if (now_sec < 1700000000U) return;
        auto it = g_history.find(coin);
        if (it != g_history.end()) {
            for (const auto& s : it->second) {
                if (s.ts <= now_sec - 24 * 3600 && s.cents > 0) { has_24h = true; break; }
            }
        }
    }
    if (has_24h) return;

    FeedInfo fi = GetFeedInfo(coin);
    if (fi.valid) {
        RoundData rd;
        if (!ReadLatestRound(fi.feed_addr, rd)) return;
        BackfillHistory(coin, fi.feed_addr, rd);
        return;
    }
    if (!IsContractAddress(coin)) return;

    // 无 Chainlink feed：用 Uniswap V3 池子的 TWAP 曲线
    std::string pool;
    if (!EnsurePool(coin, pool)) return;
    FeedInfo eth = GetFeedInfo("ethereum");
    RoundData eth_rd;
    if (!eth.valid || !ReadLatestRound(eth.feed_addr, eth_rd)) return;
    DexHistory(coin, pool, static_cast<double>(eth_rd.answer) / 1e8);
}

bool ReadOraclePriceUsd(const std::string& coin, double& price_usd) {
    FeedInfo fi = GetFeedInfo(coin);
    if (!fi.valid) {
        bool addr = IsContractAddress(coin);
        ESP_LOGW(kTag, "no feed for %s (contract=%d)", coin.c_str(), (int)addr);
        return addr ? DexPriceUsd(coin, price_usd) : false;
    }
    RoundData rd;
    if (!ReadLatestRound(fi.feed_addr, rd)) return false;

    uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
    if (rd.updated_at > 0 && now_sec > static_cast<uint32_t>(rd.updated_at) + 7200) {
        ESP_LOGW(kTag, "oracle stale: %s updated_at=%lld", coin.c_str(), (long long)rd.updated_at);
        // 不硬失败：有些 feed 心跳长，但仍可作为参考
    }

    double denom = 1.0;
    for (int i = 0; i < fi.decimals; i++) denom *= 10.0;
    price_usd = static_cast<double>(rd.answer) / denom;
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

// 按时间戳插入（用于历史回填），保持有序去重
void RecordSampleAt(const std::string& coin, uint32_t ts, double price_usd) {
    if (ts < 1700000000U) return;
    auto& v = g_history[coin];
    int32_t cents = static_cast<int32_t>(price_usd * 10000.0);
    for (auto& s : v) {
        if (s.ts == ts) { s.cents = cents; return; }
    }
    Sample s;
    s.ts = ts;
    s.cents = cents;
    v.push_back(s);
    std::sort(v.begin(), v.end(), [](const Sample& a, const Sample& b) { return a.ts < b.ts; });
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
// 兼容旧管理页字段；不再用于任何行情请求。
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

// 7 天历史由 RecordSample() 从 Chainlink 预言机价格本地积累，首次开机后逐步填充。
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
    static std::once_flag hist_load_flag;
    std::call_once(hist_load_flag, []() {
        std::lock_guard<std::mutex> lock(g_mutex);
        LoadHistory();
    });

    std::string fiat;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        fiat = g_fiat;
    }

    std::map<std::string, Quote> fresh;
    bool any = false;
    for (const auto& id : ids) {
        ESP_LOGI(kTag, "refresh %s", id.c_str());
        MaybeBackfill(id); // 首启用链上历史 round 回填，避免涨跌幅/走势为空
        double usd = 0;
        if (!ReadOraclePriceUsd(id, usd)) {
            ESP_LOGW(kTag, "no price for %s", id.c_str());
            continue;
        }
        double p = (fiat == "usd") ? usd : UsdToFiat(usd, fiat);
        if (p <= 0 && fiat != "usd") continue;
        if (p <= 0) continue;

        Quote q;
        q.price = p;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            RecordSample(id, usd); // 历史统一按 USD 存
            q.change = Calc24hChange(id, usd);
            // 更准确：看是否有24h前样本
            auto it = g_history.find(id);
            q.has_change = false;
            if (it != g_history.end()) {
                uint32_t now_sec = static_cast<uint32_t>(time(nullptr));
                uint32_t target = now_sec - 24 * 3600;
                for (const auto& s : it->second) {
                    if (s.ts <= target && s.cents > 0) { q.has_change = true; break; }
                }
            }
        }
        fresh[id] = q;
        any = true;
        ESP_LOGI(kTag, "oracle %s = %.6f USD (fiat=%.6f chg=%.2f%%)", id.c_str(), usd, p, q.change);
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
