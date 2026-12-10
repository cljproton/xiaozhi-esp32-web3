#include "web3_internal.h"

#include <cJSON.h>
#include <esp_log.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr const char* kTag = "web3_evm";
constexpr const char* kRpcKey = "rpcs";
constexpr const char* kTokenKey = "tokens";
constexpr const char* kBcacheKey = "evm_bal_cache";
constexpr size_t kMaxBlob = 8192;
constexpr size_t kMaxRpcs = 8;
constexpr size_t kMaxTokens = 32;
constexpr size_t kMaxWalletsPerBatch = 16;
constexpr int kMaxCalls = 120;

struct RpcPreset {
    const char* name;
    const char* url;
    const char* symbol;
    const char* cg;
    int chain_id;
    bool enabled;
};

// 六条常用链，默认只启用 Ethereum：请求最少，用户要别的链自己去管理页勾。
const RpcPreset kRpcPresets[] = {
    {"Ethereum", "https://ethereum-rpc.publicnode.com", "ETH", "ethereum", 1, true},
    {"BSC", "https://bsc-rpc.publicnode.com", "BNB", "binancecoin", 56, false},
    {"Polygon", "https://polygon-bor-rpc.publicnode.com", "POL", "matic-network", 137, false},
    {"Base", "https://base-rpc.publicnode.com", "ETH", "ethereum", 8453, false},
    {"Arbitrum", "https://arbitrum-one-rpc.publicnode.com", "ETH", "ethereum", 42161, false},
    {"Optimism", "https://optimism-rpc.publicnode.com", "ETH", "ethereum", 10, false},
};

// 合约地址与 decimals 都逐条用链上 symbol()/decimals() 核对过。
struct TokenPreset {
    int chain_id;
    const char* addr;
    const char* symbol;
    const char* cg;
    int decimals;
};
const TokenPreset kTokenPresets[] = {
    {1, "0xdAC17F958D2ee523a2206206994597C13D831ec7", "USDT", "tether", 6},
    {1, "0xA0b86991c6218b36c1d19D4a2e9Eb0cE3606eB48", "USDC", "usd-coin", 6},
    {1, "0x6B175474E89094C44Da98b954EedeAC495271d0F", "DAI", "dai", 18},
    {1, "0xC02aaA39b223FE8D0A0e5C4F27eAD9083C756Cc2", "WETH", "weth", 18},
    {1, "0x2260FAC5E5542a773Aa44fBCfeDf7C193bc2C599", "WBTC", "0x2260fac5e5542a773aa44fbcfeDf7C193bc2C599", 8},
    {1, "0x514910771AF9Ca656af840dff83E8264EcF986CA", "LINK", "chainlink", 18},
    {1, "0x1f9840a85d5aF5bf1D1762F925BDADdC4201F984", "UNI", "uniswap", 18},
    {1, "0x7Fc66500c84A76Ad7e9c93437bFc5Ac33E2DDaE9", "AAVE", "aave", 18},
    {1, "0xae7ab96520DE3A18E5e111B5EaAb095312D7fE84", "STETH", "staked-ether", 18},
    {56, "0x55d398326f99059fF775485246999027B3197955", "USDT", "tether", 18},
    {56, "0x8AC76a51cc950d9822D68b83fE1Ad97B32Cd580d", "USDC", "usd-coin", 18},
    {56, "0xbb4CdB9CBd36B01bD1cBaEBF2De08d9173bc095c", "WBNB", "binancecoin", 18},
    {56, "0x7130d2A12B9BCbFAe4f2634d864A1Ee1Ce3Ead9c", "BTCB", "bitcoin", 18},
    {56, "0x0E09FaBB73Bd3Ade0a17ECC321fD13a19e81cE82", "CAKE", "0x152649ea73beab28c5b49b26eb48f7ead6d4c898", 18},
    {137, "0xc2132D05D31c914a87C6611C10748AEb04B58e8F", "USDT", "tether", 6},
    {137, "0x3c499c542cEF5E3811e1192ce70d8cC03d5c3359", "USDC", "usd-coin", 6},
    {137, "0x7ceB23fD6bC0adD59E62ac25578270cFf1b9f619", "WETH", "weth", 18},
    {137, "0x0d500B1d8E8eF31E21C99d1Db9A6444d3ADf1270", "WPOL", "matic-network", 18},
    {137, "0x8f3Cf7ad23Cd3CaDbD9735AFf958023239c6A063", "DAI", "dai", 18},
    {137, "0x53E0bca35eC356BD5ddDFebbD1Fc0fD03FaBad39", "LINK", "chainlink", 18},
    {8453, "0x833589fCD6eDb6E08f4c7C32D4f71b54bdA02913", "USDC", "usd-coin", 6},
    {8453, "0x4200000000000000000000000000000000000006", "WETH", "weth", 18},
    {8453, "0x50c5725949A6F0c72E6C4a641F24049A917DB0Cb", "DAI", "dai", 18},
    {8453, "0x2Ae3F1Ec7F1F5012CFEab0185bfc7aa3cf0DEc22", "CBETH", "0xbe9895146f7af43049ca1c1ae358b0541ea49704", 18},
    {42161, "0xFd086bC7CD5C481DCC9C85ebE478A1C0b69FCbb9", "USDT", "tether", 6},
    {42161, "0xaf88d065e77c8cC2239327C5EDb3A432268e5831", "USDC", "usd-coin", 6},
    {42161, "0x82aF49447D8a07e3bd95BD0d56f35241523fBab1", "WETH", "weth", 18},
    {42161, "0x912CE59144191C1204E64559FE8253a0e49E6548", "ARB", "arbitrum", 18},
    {42161, "0xDA10009cBd5D07dd0CeCc66161FC93D7c9000da1", "DAI", "dai", 18},
    {42161, "0xf97f4df75117a78c1A5a0DBb814Af92458539FB4", "LINK", "chainlink", 18},
    {10, "0x94b008aA00579c1307B0EF2c499aD98a8ce58e58", "USDT", "tether", 6},
    {10, "0x0b2C639c533813f4Aa9D7837CAf62653d097Ff85", "USDC", "usd-coin", 6},
    {10, "0x4200000000000000000000000000000000000006", "WETH", "weth", 18},
    {10, "0xDA10009cBd5D07dd0CeCc66161FC93D7c9000da1", "DAI", "dai", 18},
    {10, "0x350a791Bfc2C21F9Ed5d10980Dad2e2638ffa7f6", "LINK", "chainlink", 18},
};

struct ChainMeta {
    int id;
    const char* symbol;
    const char* cg;
};
const ChainMeta kChains[] = {
    {1, "ETH", "ethereum"},   {56, "BNB", "binancecoin"}, {137, "POL", "matic-network"},
    {8453, "ETH", "ethereum"}, {42161, "ETH", "ethereum"}, {10, "ETH", "ethereum"},
};

struct Call {
    std::string key;
    int decimals;
};

std::mutex g_mutex;
std::map<std::string, std::string> g_balances;  // "rpc|addr|token" -> 已格式化余额

const ChainMeta* FindChain(int chain_id) {
    for (const auto& c : kChains) {
        if (c.id == chain_id) {
            return &c;
        }
    }
    return nullptr;
}

bool IsHex(const std::string& s) {
    for (char c : s) {
        if (!isxdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return !s.empty();
}

bool IsEthAddr(const std::string& a) {
    return a.size() == 42 && a[0] == '0' && (a[1] == 'x' || a[1] == 'X') && IsHex(a.substr(2));
}

// URL 会真的发出去，必须拦住注入；key 只允许不会改变 URL 结构的字符。
bool IsHttpsUrl(const std::string& u) {
    if (u.size() < 10 || u.size() > 200 || u.rfind("https://", 0) != 0) {
        return false;
    }
    for (char c : u) {
        if (c == ' ' || c == '"' || c == '\'' || c == '\\' || c == '\n' || c == '\r') {
            return false;
        }
    }
    return true;
}

bool IsSecret(const std::string& k) {
    if (k.size() > 128) {
        return false;
    }
    for (char c : k) {
        if (!(isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' ||
              c == '~' || c == ':' || c == '=' || c == '+')) {
            return false;
        }
    }
    return true;
}

std::string ResolveUrl(const web3::RpcConfig& rpc) {
    std::string url = rpc.url;
    size_t at = url.find("{key}");
    if (at != std::string::npos) {
        if (rpc.key.empty()) {
            return "";
        }
        url.replace(at, 5, rpc.key);
    }
    if (!IsHttpsUrl(url)) {
        return "";
    }
    return url;
}

std::vector<web3::RpcConfig> LoadRpcs() {
    std::vector<web3::RpcConfig> rpcs;
    std::string blob = web3::NvsGet(kRpcKey, kMaxBlob);
    cJSON* root = cJSON_Parse(blob.c_str());
    if (cJSON_IsArray(root)) {
        for (cJSON* item = root->child; item != nullptr && rpcs.size() < kMaxRpcs; item = item->next) {
            cJSON* name = cJSON_GetObjectItem(item, "name");
            cJSON* url = cJSON_GetObjectItem(item, "url");
            if (!cJSON_IsString(name) || !cJSON_IsString(url) || !IsHttpsUrl(url->valuestring)) {
                continue;
            }
            web3::RpcConfig rpc;
            rpc.name = name->valuestring;
            rpc.url = url->valuestring;
            cJSON* key = cJSON_GetObjectItem(item, "key");
            cJSON* symbol = cJSON_GetObjectItem(item, "symbol");
            cJSON* cg = cJSON_GetObjectItem(item, "cg");
            cJSON* chain = cJSON_GetObjectItem(item, "chain_id");
            cJSON* enabled = cJSON_GetObjectItem(item, "enabled");
            rpc.key = cJSON_IsString(key) ? key->valuestring : "";
            rpc.symbol = cJSON_IsString(symbol) ? symbol->valuestring : "";
            rpc.cg = cJSON_IsString(cg) ? cg->valuestring : "";
            rpc.chain_id = cJSON_IsNumber(chain) ? chain->valueint : 0;
            rpc.enabled = !cJSON_IsBool(enabled) || cJSON_IsTrue(enabled);
            rpcs.push_back(rpc);
        }
    }
    cJSON_Delete(root);

    if (rpcs.empty()) {
        for (const auto& p : kRpcPresets) {
            web3::RpcConfig rpc;
            rpc.name = p.name;
            rpc.url = p.url;
            rpc.symbol = p.symbol;
            rpc.cg = p.cg;
            rpc.chain_id = p.chain_id;
            rpc.enabled = p.enabled;
            rpcs.push_back(rpc);
        }
    }
    return rpcs;
}

bool SaveRpcs(const std::vector<web3::RpcConfig>& rpcs) {
    cJSON* root = cJSON_CreateArray();
    for (const auto& rpc : rpcs) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", rpc.name.c_str());
        cJSON_AddStringToObject(item, "url", rpc.url.c_str());
        cJSON_AddStringToObject(item, "key", rpc.key.c_str());
        cJSON_AddStringToObject(item, "symbol", rpc.symbol.c_str());
        cJSON_AddStringToObject(item, "cg", rpc.cg.c_str());
        cJSON_AddNumberToObject(item, "chain_id", rpc.chain_id);
        cJSON_AddBoolToObject(item, "enabled", rpc.enabled);
        cJSON_AddItemToArray(root, item);
    }
    char* text = cJSON_PrintUnformatted(root);
    std::string blob = text != nullptr ? text : "[]";
    cJSON_free(text);
    cJSON_Delete(root);
    return web3::NvsSet(kRpcKey, blob);
}

std::vector<web3::TokenConfig> LoadTokens() {
    std::vector<web3::TokenConfig> tokens;
    std::string blob = web3::NvsGet(kTokenKey, kMaxBlob);
    cJSON* root = cJSON_Parse(blob.c_str());
    if (cJSON_IsArray(root)) {
        for (cJSON* item = root->child; item != nullptr && tokens.size() < kMaxTokens; item = item->next) {
            cJSON* rpc = cJSON_GetObjectItem(item, "rpc");
            cJSON* addr = cJSON_GetObjectItem(item, "addr");
            cJSON* symbol = cJSON_GetObjectItem(item, "symbol");
            if (!cJSON_IsString(rpc) || !cJSON_IsString(addr) || !cJSON_IsString(symbol)) {
                continue;
            }
            web3::TokenConfig token;
            token.rpc = rpc->valuestring;
            token.addr = addr->valuestring;
            token.symbol = symbol->valuestring;
            cJSON* cg = cJSON_GetObjectItem(item, "cg");
            cJSON* decimals = cJSON_GetObjectItem(item, "decimals");
            cJSON* preset = cJSON_GetObjectItem(item, "preset");
            token.cg = cJSON_IsString(cg) ? cg->valuestring : "";
            token.decimals = cJSON_IsNumber(decimals) ? decimals->valueint : 18;
            token.preset = cJSON_IsTrue(preset);
            if (token.decimals < 0 || token.decimals > 36) {
                continue;
            }
            tokens.push_back(token);
        }
    }
    cJSON_Delete(root);
    return tokens;
}

bool SaveTokens(const std::vector<web3::TokenConfig>& tokens) {
    cJSON* root = cJSON_CreateArray();
    for (const auto& token : tokens) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "rpc", token.rpc.c_str());
        cJSON_AddStringToObject(item, "addr", token.addr.c_str());
        cJSON_AddStringToObject(item, "symbol", token.symbol.c_str());
        cJSON_AddStringToObject(item, "cg", token.cg.c_str());
        cJSON_AddNumberToObject(item, "decimals", token.decimals);
        cJSON_AddBoolToObject(item, "preset", token.preset);
        cJSON_AddItemToArray(root, item);
    }
    char* text = cJSON_PrintUnformatted(root);
    std::string blob = text != nullptr ? text : "[]";
    cJSON_free(text);
    cJSON_Delete(root);
    return web3::NvsSet(kTokenKey, blob);
}

std::string BalanceKey(const std::string& rpc, const std::string& addr, const char* token) {
    return rpc + "|" + addr + "|" + token;
}

std::string BalanceOf(const std::string& rpc, const std::string& addr, const char* token) {
    std::lock_guard<std::mutex> lock(g_mutex);
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::string blob = web3::NvsGet(kBcacheKey, 4096);
        cJSON* root = cJSON_Parse(blob.c_str());
        if (root != nullptr) {
            for (cJSON* e = root->child; e != nullptr; e = e->next) {
                if (cJSON_IsString(e) && e->valuestring) g_balances[e->string] = e->valuestring;
            }
            cJSON_Delete(root);
        }
    }
    auto it = g_balances.find(BalanceKey(rpc, addr, token));
    return it != g_balances.end() ? it->second : "";
}

bool IsZeroAmount(const std::string& amount) {
    for (char c : amount) {
        if (c != '0' && c != '.') {
            return false;
        }
    }
    return true;
}

bool RpcCall(const std::string& url, const std::string& body, std::string& resp) {
    web3::AllowHost(url);
    return web3::HttpPost(url, body, resp);
}

bool DetectChainId(const std::string& url, int& chain_id) {
    std::string resp;
    if (!RpcCall(url, R"({"jsonrpc":"2.0","id":1,"method":"eth_chainId","params":[]})", resp)) {
        return false;
    }
    cJSON* root = cJSON_Parse(resp.c_str());
    cJSON* result = cJSON_GetObjectItem(root, "result");
    bool ok = cJSON_IsString(result) && result->valuestring[0] != '\0';
    if (ok) {
        chain_id = static_cast<int>(strtoul(result->valuestring, nullptr, 16));
    }
    cJSON_Delete(root);
    return ok;
}

unsigned long long HexValue(const std::string& hex, size_t offset, size_t chars) {
    if (offset + chars > hex.size()) {
        return 0;
    }
    return strtoull(hex.substr(offset, chars).c_str(), nullptr, 16);
}

std::string DecodeAbiString(const std::string& hex) {
    if (hex.size() < 3 || hex[0] != '0') {
        return "";
    }
    std::string d = hex.substr(2);
    std::string out;
    unsigned long long offset = HexValue(d, 0, d.size() >= 64 ? 64 : d.size());
    size_t pos = static_cast<size_t>(offset) * 2;
    if (d.size() >= pos + 64) {
        unsigned long long len = HexValue(d, pos, 64);
        if (len > 0 && len <= 64 && d.size() >= pos + 64 + len * 2) {
            for (size_t i = 0; i < len; i++) {
                out.push_back(static_cast<char>(HexValue(d, pos + 64 + i * 2, 2)));
            }
        }
    } else {
        // 老合约用 bytes32 存符号
        for (size_t i = 0; i + 1 < 64 && i + 1 < d.size(); i += 2) {
            char c = static_cast<char>(HexValue(d, i, 2));
            if (c == '\0') {
                break;
            }
            out.push_back(c);
        }
    }
    return out;
}

std::string SanitizeSymbol(const std::string& raw) {
    std::string out;
    for (char c : raw) {
        if (out.size() >= 12) {
            break;
        }
        if (isalnum(static_cast<unsigned char>(c)) || c == '$' || c == '.' || c == '-') {
            out.push_back(static_cast<char>(toupper(static_cast<unsigned char>(c))));
        }
    }
    return out;
}

bool FetchTokenMeta(const std::string& url, const std::string& addr, std::string& symbol, int& decimals) {
    std::string body = "[";
    body += R"({"jsonrpc":"2.0","id":1,"method":"eth_call","params":[{"to":")" + addr +
            R"(","data":"0x95d89b41"},"latest"]},)";
    body += R"({"jsonrpc":"2.0","id":2,"method":"eth_call","params":[{"to":")" + addr +
            R"(","data":"0x313ce567"},"latest"]})";
    body += "]";

    std::string resp;
    if (!RpcCall(url, body, resp)) {
        return false;
    }
    cJSON* root = cJSON_Parse(resp.c_str());
    if (root == nullptr) {
        return false;
    }
    for (cJSON* item = root->child; item != nullptr; item = item->next) {
        cJSON* id = cJSON_GetObjectItem(item, "id");
        cJSON* result = cJSON_GetObjectItem(item, "result");
        if (!cJSON_IsNumber(id) || !cJSON_IsString(result)) {
            continue;
        }
        if (id->valueint == 1) {
            symbol = SanitizeSymbol(DecodeAbiString(result->valuestring));
        } else if (id->valueint == 2) {
            std::string d = result->valuestring;
            if (d.size() >= 66) {
                decimals = static_cast<int>(HexValue(d.substr(2), 0, 64));
            }
        }
    }
    cJSON_Delete(root);
    return !symbol.empty() && decimals >= 0 && decimals <= 36;
}

}  // namespace

namespace web3 {

std::string HexToDecimal(const std::string& hex) {
    std::string h = hex;
    if (h.size() > 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) {
        h = h.substr(2);
    }
    if (h.empty()) {
        return "0";
    }
    std::vector<int> dec = {0};
    for (char c : h) {
        int v;
        if (c >= '0' && c <= '9') {
            v = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            v = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            v = c - 'A' + 10;
        } else {
            return "0";
        }
        int carry = v;
        for (auto it = dec.rbegin(); it != dec.rend(); ++it) {
            int x = *it * 16 + carry;
            *it = x % 10;
            carry = x / 10;
        }
        while (carry > 0) {
            dec.insert(dec.begin(), carry % 10);
            carry /= 10;
        }
    }
    std::string out;
    size_t i = 0;
    while (i + 1 < dec.size() && dec[i] == 0) {
        i++;
    }
    for (; i < dec.size(); i++) {
        out.push_back(static_cast<char>('0' + dec[i]));
    }
    return out;
}

std::string FormatUnits(const std::string& digits, int decimals) {
    if (digits.empty() || digits.size() > 80) {
        return "0";
    }
    for (char c : digits) {
        if (c < '0' || c > '9') {
            return "0";
        }
    }
    std::string s = digits;
    while (s.size() > 1 && s[0] == '0') {
        s.erase(0, 1);
    }
    if (decimals <= 0) {
        return s;
    }
    if (s.size() <= static_cast<size_t>(decimals)) {
        s.insert(0, decimals - s.size() + 1, '0');
    }
    s.insert(s.size() - decimals, 1, '.');
    size_t dot = s.find('.');
    // 最多 8 位小数，避免 18 位 wei 把屏幕撑爆
    if (s.size() > dot + 1 + 8) {
        s.resize(dot + 1 + 8);
    }
    while (s.size() > dot + 3 && s.back() == '0') {
        s.pop_back();
    }
    return s;
}

bool AddRpc(const std::string& name, const std::string& url, const std::string& key,
            const std::string& symbol, std::string& err) {
    if (name.empty() || name.size() > 16) {
        err = "名称需要 1-16 字节";
        return false;
    }
    if (!IsHttpsUrl(url)) {
        err = "RPC 必须是 https:// 开头的完整 URL";
        return false;
    }
    if (url.find("{key}") != std::string::npos && key.empty()) {
        err = "URL 里有 {key} 占位，必须填 key";
        return false;
    }
    if (!IsSecret(key)) {
        err = "key 含有不允许的字符";
        return false;
    }
    for (char c : name) {
        if (c == '"' || c == '\\' || c == '\'' || c == ' ') {
            err = "名称含有不允许的字符";
            return false;
        }
    }

    auto rpcs = LoadRpcs();
    if (rpcs.size() >= kMaxRpcs) {
        err = "RPC 数量已达上限";
        return false;
    }
    for (const auto& rpc : rpcs) {
        if (rpc.name == name) {
            err = "名称已存在";
            return false;
        }
    }

    RpcConfig rpc;
    rpc.name = name;
    rpc.url = url;
    rpc.key = key;

    std::string resolved = ResolveUrl(rpc);
    if (resolved.empty()) {
        err = "URL 或 key 无效";
        return false;
    }
    if (!DetectChainId(resolved, rpc.chain_id)) {
        err = "连不上该 RPC，未识别链";
        return false;
    }

    std::string given = SanitizeSymbol(symbol);
    const ChainMeta* meta = FindChain(rpc.chain_id);
    if (!given.empty()) {
        rpc.symbol = given;
    } else if (meta != nullptr) {
        rpc.symbol = meta->symbol;
    } else {
        err = "未知链，请填写原生币符号";
        return false;
    }
    rpc.cg = (meta != nullptr && (given.empty() || given == meta->symbol)) ? meta->cg : "";
    rpc.enabled = true;

    rpcs.push_back(rpc);
    if (!SaveRpcs(rpcs)) {
        err = "保存失败（NVS 空间不足）";
        return false;
    }
    ESP_LOGI(kTag, "rpc 已添加 chain_id=%d", rpc.chain_id);
    return true;
}

bool RemoveRpc(const std::string& name) {
    auto rpcs = LoadRpcs();
    size_t before = rpcs.size();
    rpcs.erase(std::remove_if(rpcs.begin(), rpcs.end(),
                              [&name](const RpcConfig& r) { return r.name == name; }),
               rpcs.end());
    if (rpcs.size() == before) {
        return false;
    }
    auto tokens = LoadTokens();
    tokens.erase(std::remove_if(tokens.begin(), tokens.end(),
                                [&name](const TokenConfig& t) { return t.rpc == name; }),
                 tokens.end());
    SaveTokens(tokens);
    return SaveRpcs(rpcs);
}

bool SetRpcEnabled(const std::string& name, bool enabled) {
    auto rpcs = LoadRpcs();
    for (auto& rpc : rpcs) {
        if (rpc.name == name) {
            rpc.enabled = enabled;
            return SaveRpcs(rpcs);
        }
    }
    return false;
}

bool SetPresetToken(const std::string& rpc_name, const std::string& symbol, bool enabled,
                    std::string& err) {
    auto rpcs = LoadRpcs();
    const RpcConfig* rpc = nullptr;
    for (const auto& r : rpcs) {
        if (r.name == rpc_name) {
            rpc = &r;
        }
    }
    if (rpc == nullptr) {
        err = "RPC 不存在";
        return false;
    }
    const TokenPreset* preset = nullptr;
    for (const auto& p : kTokenPresets) {
        if (p.chain_id == rpc->chain_id && symbol == p.symbol) {
            preset = &p;
        }
    }
    if (preset == nullptr) {
        err = "该链没有这个预置代币";
        return false;
    }

    auto tokens = LoadTokens();
    auto it = std::find_if(tokens.begin(), tokens.end(), [&](const TokenConfig& t) {
        return t.rpc == rpc_name && t.addr == preset->addr;
    });
    if (enabled && it == tokens.end()) {
        if (tokens.size() >= kMaxTokens) {
            err = "代币数量已达上限";
            return false;
        }
        TokenConfig token;
        token.rpc = rpc_name;
        token.addr = preset->addr;
        token.symbol = preset->symbol;
        token.cg = preset->cg;
        token.decimals = preset->decimals;
        token.preset = true;
        tokens.push_back(token);
    } else if (!enabled && it != tokens.end()) {
        tokens.erase(it);
    }
    if (!SaveTokens(tokens)) {
        err = "保存失败（NVS 空间不足）";
        return false;
    }
    return true;
}

bool AddCustomToken(const std::string& rpc_name, const std::string& addr, const std::string& symbol,
                    const std::string& decimals, std::string& err) {
    if (!IsEthAddr(addr)) {
        err = "合约地址必须是 0x 开头的 40 位十六进制";
        return false;
    }
    auto rpcs = LoadRpcs();
    const RpcConfig* rpc = nullptr;
    for (const auto& r : rpcs) {
        if (r.name == rpc_name) {
            rpc = &r;
        }
    }
    if (rpc == nullptr) {
        err = "先添加并启用该链的 RPC";
        return false;
    }

    auto tokens = LoadTokens();
    if (tokens.size() >= kMaxTokens) {
        err = "代币数量已达上限";
        return false;
    }
    for (const auto& token : tokens) {
        if (token.rpc == rpc_name && token.addr == addr) {
            err = "该代币已存在";
            return false;
        }
    }

    TokenConfig token;
    token.rpc = rpc_name;
    token.addr = addr;
    token.symbol = SanitizeSymbol(symbol);
    token.decimals = -1;

    if (token.symbol.empty() || decimals.empty()) {
        std::string resolved = ResolveUrl(*rpc);
        std::string detected_symbol = token.symbol;
        int detected_decimals = -1;
        if (resolved.empty() || !FetchTokenMeta(resolved, addr, detected_symbol, detected_decimals)) {
            err = "链上读取失败，请手动填写符号和精度";
            return false;
        }
        token.symbol = detected_symbol;
        token.decimals = detected_decimals;
    } else {
        for (char c : decimals) {
            if (!isdigit(static_cast<unsigned char>(c))) {
                err = "精度必须是 0-36 的整数";
                return false;
            }
        }
        token.decimals = atoi(decimals.c_str());
        if (token.decimals < 0 || token.decimals > 36) {
            err = "精度必须是 0-36 的整数";
            return false;
        }
    }

    token.cg = "";
    token.preset = false;
    tokens.push_back(token);
    if (!SaveTokens(tokens)) {
        err = "保存失败（NVS 空间不足）";
        return false;
    }
    return true;
}

bool RemoveToken(const std::string& rpc_name, const std::string& addr) {
    auto tokens = LoadTokens();
    size_t before = tokens.size();
    tokens.erase(std::remove_if(tokens.begin(), tokens.end(),
                                [&](const TokenConfig& t) { return t.rpc == rpc_name && t.addr == addr; }),
                 tokens.end());
    if (tokens.size() == before) {
        return false;
    }
    return SaveTokens(tokens);
}

bool RefreshEvmBalances() {
    auto wallets = GetWallets();
    std::vector<WalletInfo> evm;
    for (const auto& w : wallets) {
        if (w.chain == "ETH") {
            evm.push_back(w);
        }
    }
    if (evm.empty()) {
        return true;  // 没登记 EVM 地址就不发任何请求
    }
    if (evm.size() > kMaxWalletsPerBatch) {
        evm.resize(kMaxWalletsPerBatch);
    }

    bool all_ok = true;
    auto rpcs = LoadRpcs();
    auto tokens = LoadTokens();

    for (const auto& rpc : rpcs) {
        if (!rpc.enabled) {
            continue;
        }
        std::string url = ResolveUrl(rpc);
        if (url.empty()) {
            all_ok = false;
            continue;
        }

        std::string body = "[";
        std::vector<Call> calls;
        auto add_call = [&](const std::string& call, const std::string& key, int decimals) {
            if (calls.size() >= kMaxCalls) {
                return false;
            }
            if (!calls.empty()) {
                body += ",";
            }
            body += call;
            calls.push_back({key, decimals});
            return true;
        };

        std::vector<const TokenConfig*> rpc_tokens;
        for (const auto& token : tokens) {
            if (token.rpc == rpc.name) {
                rpc_tokens.push_back(&token);
            }
        }

        for (const auto& w : evm) {
            char buf[256];
            snprintf(buf, sizeof(buf),
                     R"({"jsonrpc":"2.0","id":%u,"method":"eth_getBalance","params":["%s","latest"]})",
                     static_cast<unsigned>(calls.size() + 1), w.addr.c_str());
            if (!add_call(buf, BalanceKey(rpc.name, w.addr, "native"), 18)) {
                break;
            }
            for (const auto* token : rpc_tokens) {
                snprintf(buf, sizeof(buf),
                         R"({"jsonrpc":"2.0","id":%u,"method":"eth_call","params":[{"to":"%s","data":"0x70a08231000000000000000000000000%s"},"latest"]})",
                         static_cast<unsigned>(calls.size() + 1), token->addr.c_str(),
                         w.addr.c_str() + 2);
                if (!add_call(buf, BalanceKey(rpc.name, w.addr, token->addr.c_str()), token->decimals)) {
                    break;
                }
            }
        }
        body += "]";
        if (calls.empty()) {
            continue;
        }

        std::string resp;
        if (!RpcCall(url, body, resp)) {
            all_ok = false;
            continue;
        }
        cJSON* root = cJSON_Parse(resp.c_str());
        if (!cJSON_IsArray(root)) {
            cJSON_Delete(root);
            all_ok = false;
            continue;
        }
        int matched = 0;
        for (cJSON* item = root->child; item != nullptr; item = item->next) {
            cJSON* id = cJSON_GetObjectItem(item, "id");
            cJSON* result = cJSON_GetObjectItem(item, "result");
            if (!cJSON_IsNumber(id) || !cJSON_IsString(result)) {
                continue;
            }
            size_t index = static_cast<size_t>(id->valueint) - 1;
            if (index >= calls.size()) {
                continue;
            }
            std::string amount = FormatUnits(HexToDecimal(result->valuestring), calls[index].decimals);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_balances[calls[index].key] = amount;
            }
            matched++;
        }
        cJSON_Delete(root);
        if (matched != static_cast<int>(calls.size())) {
            all_ok = false;
        }
    }
    if (all_ok) {
        std::lock_guard<std::mutex> lock(g_mutex);
        cJSON* root = cJSON_CreateObject();
        for (const auto& kv : g_balances) {
            cJSON_AddStringToObject(root, kv.first.c_str(), kv.second.c_str());
        }
        char* text = cJSON_PrintUnformatted(root);
        if (text != nullptr) { web3::NvsSet(kBcacheKey, text); cJSON_free(text); }
        cJSON_Delete(root);
    }
    return all_ok;
}

std::vector<std::string> CollectCoinIds() {
    std::vector<std::string> ids = {"bitcoin", "ethereum"};
    auto add = [&ids](const std::string& id) {
        if (id.empty()) {
            return;
        }
        if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
            ids.push_back(id);
        }
    };
    for (const auto& rpc : LoadRpcs()) {
        if (rpc.enabled) {
            add(rpc.cg);
        }
    }
    auto rpcs = LoadRpcs();
    for (const auto& token : LoadTokens()) {
        for (const auto& rpc : rpcs) {
            if (rpc.name == token.rpc && rpc.enabled) {
                add(token.cg);
                if (token.cg.empty() && !token.addr.empty()) {
                    add(token.addr); // 自定义代币：按合约地址查价格
                }
            }
        }
    }
    return ids;
}

std::string EvmConfigJson() {
    auto rpcs = LoadRpcs();
    auto tokens = LoadTokens();

    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    for (const auto& rpc : rpcs) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", rpc.name.c_str());
        cJSON_AddStringToObject(item, "url", rpc.url.c_str());
        cJSON_AddStringToObject(item, "symbol", rpc.symbol.c_str());
        cJSON_AddNumberToObject(item, "chain_id", rpc.chain_id);
        cJSON_AddBoolToObject(item, "enabled", rpc.enabled);
        cJSON_AddBoolToObject(item, "has_key", !rpc.key.empty());

        cJSON* enabled = cJSON_CreateArray();
        for (const auto& token : tokens) {
            if (token.rpc != rpc.name) {
                continue;
            }
            cJSON* t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "addr", token.addr.c_str());
            cJSON_AddStringToObject(t, "symbol", token.symbol.c_str());
            cJSON_AddNumberToObject(t, "decimals", token.decimals);
            cJSON_AddBoolToObject(t, "has_price", !token.cg.empty());
            cJSON_AddBoolToObject(t, "preset", token.preset);
            cJSON_AddItemToArray(enabled, t);
        }
        cJSON_AddItemToObject(item, "tokens", enabled);

        cJSON* available = cJSON_CreateArray();
        for (const auto& preset : kTokenPresets) {
            if (preset.chain_id != rpc.chain_id) {
                continue;
            }
            cJSON* t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "addr", preset.addr);
            cJSON_AddStringToObject(t, "symbol", preset.symbol);
            cJSON_AddNumberToObject(t, "decimals", preset.decimals);
            cJSON_AddItemToArray(available, t);
        }
        cJSON_AddItemToObject(item, "available", available);
        cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(root, "rpcs", arr);

    char* text = cJSON_PrintUnformatted(root);
    std::string json = text != nullptr ? text : "{\"rpcs\":[]}";
    cJSON_free(text);
    cJSON_Delete(root);
    return json;
}

std::vector<Holding> Holdings() {
    std::vector<Holding> rows;
    auto wallets = GetWallets();

    auto attach_price = [](Holding& h, const std::string& cg, const std::string& amount) {
        double price = 0;
        double change = 0;
        if (cg.empty() || !PriceOf(cg, price, change)) {
            return;
        }
        h.has_price = true;
        h.change = change;
        h.fiat = price * strtod(amount.c_str(), nullptr);
    };

    for (const auto& w : wallets) {
        if (w.chain == "BTC") {
            std::string amount = CachedBalance(w.addr);
            if (amount.empty() || IsZeroAmount(amount)) {
                continue;
            }
            Holding h;
            h.alias = w.alias;
            h.address = w.addr;
            h.chain = "Bitcoin";
            h.symbol = "BTC";
            h.coin_id = "bitcoin";
            h.amount = amount;
            attach_price(h, "bitcoin", amount);
            rows.push_back(h);
        } else if (w.chain == "ETH") {
            for (const auto& rpc : LoadRpcs()) {
                if (!rpc.enabled) {
                    continue;
                }
                Holding native;
                native.alias = w.alias;
                native.address = w.addr;
                native.chain = rpc.name;
                native.symbol = rpc.symbol;
                native.coin_id = rpc.cg;
                native.amount = BalanceOf(rpc.name, w.addr, "native");
                if (!native.amount.empty() && !IsZeroAmount(native.amount)) {
                    attach_price(native, rpc.cg, native.amount);
                    rows.push_back(native);
                }
                for (const auto& token : LoadTokens()) {
                    if (token.rpc != rpc.name) {
                        continue;
                    }
                    Holding h;
                    h.alias = w.alias;
                    h.address = w.addr;
                    h.chain = rpc.name;
                    h.symbol = token.symbol;
                    // 没有 CoinGecko id 的自定义代币用合约地址做价格 ID，价格由 Chainlink Registry 按合约自动发现
                    h.coin_id = token.cg.empty() ? token.addr : token.cg;
                    h.amount = BalanceOf(rpc.name, w.addr, token.addr.c_str());
                    if (h.amount.empty() || IsZeroAmount(h.amount)) {
                        continue;
                    }
                    attach_price(h, h.coin_id, h.amount);
                    rows.push_back(h);
                }
            }
        }
    }
    return rows;
}

}  // namespace web3
