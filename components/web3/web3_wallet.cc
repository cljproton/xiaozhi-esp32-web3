#include "web3_internal.h"

#include <cJSON.h>
#include <esp_log.h>
#include <nvs.h>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace {

constexpr const char* kTag = "web3_wallet";
constexpr const char* kNvsKey = "wallets";
constexpr const char* kBalCacheKey = "btc_bal_cache";
constexpr size_t kMaxBlob = 4096;
constexpr size_t kMaxWallets = 16;

struct Wallet {
    std::string alias;
    std::string chain;
    std::string addr;
};

std::mutex g_mutex;
std::map<std::string, std::string> g_balances;  // addr -> 已格式化的余额

// 地址只做格式白名单：这些字符会拼进 URL，必须保证没有注入空间。
// shortcut: 不校验 bech32/base58 校验和，错一位的地址由用户自己负责。
bool IsEthAddr(const std::string& a) {
    if (a.size() != 42 || a[0] != '0' || a[1] != 'x') {
        return false;
    }
    for (size_t i = 2; i < a.size(); i++) {
        if (!isxdigit(static_cast<unsigned char>(a[i]))) {
            return false;
        }
    }
    return true;
}

bool IsBtcAddr(const std::string& a) {
    if (a.size() < 26 || a.size() > 62) {
        return false;
    }
    if (a.rfind("bc1", 0) == 0) {
        for (char c : a) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'))) {
                return false;
            }
        }
        return true;
    }
    if (a[0] != '1' && a[0] != '3') {
        return false;
    }
    for (char c : a) {
        bool ok = (c >= '1' && c <= '9') || (c >= 'A' && c <= 'H') || (c >= 'J' && c <= 'N') ||
                  (c >= 'P' && c <= 'Z') || (c >= 'a' && c <= 'k') || (c >= 'm' && c <= 'z');
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string DetectChain(const std::string& addr) {
    if (IsEthAddr(addr)) {
        return "ETH";
    }
    if (IsBtcAddr(addr)) {
        return "BTC";
    }
    return "";
}

std::string LoadBlob() {
    return web3::NvsGet(kNvsKey, kMaxBlob);
}

bool SaveBlob(const std::string& blob) {
    return web3::NvsSet(kNvsKey, blob);
}

std::vector<Wallet> ParseWallets(const std::string& blob) {
    std::vector<Wallet> wallets;
    cJSON* root = cJSON_Parse(blob.c_str());
    if (root == nullptr) {
        return wallets;
    }
    for (cJSON* item = root->child; item != nullptr && wallets.size() < kMaxWallets; item = item->next) {
        cJSON* alias = cJSON_GetObjectItem(item, "alias");
        cJSON* chain = cJSON_GetObjectItem(item, "chain");
        cJSON* addr = cJSON_GetObjectItem(item, "addr");
        if (!cJSON_IsString(alias) || !cJSON_IsString(chain) || !cJSON_IsString(addr)) {
            continue;
        }
        wallets.push_back({alias->valuestring, chain->valuestring, addr->valuestring});
    }
    cJSON_Delete(root);
    return wallets;
}

std::string BlobFrom(const std::vector<Wallet>& wallets) {
    cJSON* root = cJSON_CreateArray();
    for (const auto& w : wallets) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "alias", w.alias.c_str());
        cJSON_AddStringToObject(item, "chain", w.chain.c_str());
        cJSON_AddStringToObject(item, "addr", w.addr.c_str());
        cJSON_AddItemToArray(root, item);
    }
    char* text = cJSON_PrintUnformatted(root);
    std::string blob = text != nullptr ? text : "[]";
    cJSON_free(text);
    cJSON_Delete(root);
    return blob;
}

bool FetchBtcBalance(const std::string& addr, std::string& out) {
    std::string body;
    if (!web3::HttpGet("https://mempool.space/api/address/" + addr, body)) {
        return false;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        return false;
    }
    auto sum = [](cJSON* object, const char* key) -> long long {
        cJSON* field = cJSON_GetObjectItem(object, key);
        return cJSON_IsNumber(field) ? static_cast<long long>(cJSON_GetNumberValue(field)) : 0;
    };
    cJSON* chain_stats = cJSON_GetObjectItem(root, "chain_stats");
    cJSON* mempool_stats = cJSON_GetObjectItem(root, "mempool_stats");
    long long sats = 0;
    if (cJSON_IsObject(chain_stats)) {
        sats += sum(chain_stats, "funded_txo_sum") - sum(chain_stats, "spent_txo_sum");
    }
    if (cJSON_IsObject(mempool_stats)) {
        sats += sum(mempool_stats, "funded_txo_sum") - sum(mempool_stats, "spent_txo_sum");
    }
    cJSON_Delete(root);
    if (sats < 0) {
        sats = 0;
    }
    out = web3::FormatUnits(std::to_string(sats), 8);
    return true;
}

}  // namespace

namespace web3 {

std::string NvsGet(const char* key, size_t max_len) {
    nvs_handle_t handle;
    if (nvs_open("web3", NVS_READONLY, &handle) != ESP_OK) {
        return "";
    }
    size_t len = 0;
    if (nvs_get_blob(handle, key, nullptr, &len) != ESP_OK || len == 0 || len > max_len) {
        nvs_close(handle);
        return "";
    }
    std::string blob(len, '\0');
    esp_err_t err = nvs_get_blob(handle, key, &blob[0], &len);
    nvs_close(handle);
    if (err != ESP_OK) {
        return "";
    }
    blob.resize(len);
    return blob;
}

bool NvsSet(const char* key, const std::string& blob) {
    if (blob.size() > 4096) {
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open("web3", NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_blob(handle, key, blob.data(), blob.size());
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err == ESP_OK;
}

std::vector<WalletInfo> GetWallets() {
    std::vector<WalletInfo> out;
    for (const auto& w : ParseWallets(LoadBlob())) {
        out.push_back({w.alias, w.chain, w.addr});
    }
    return out;
}

bool AddWallet(const std::string& alias, const std::string& addr, std::string& err) {
    std::string chain = DetectChain(addr);
    if (chain.empty()) {
        err = "地址格式不支持（仅 BTC / ETH）";
        return false;
    }
    if (alias.empty() || alias.size() > 32) {
        err = "别名需要 1-32 字节";
        return false;
    }

    auto wallets = ParseWallets(LoadBlob());
    if (wallets.size() >= kMaxWallets) {
        err = "钱包数量已达上限";
        return false;
    }
    for (const auto& w : wallets) {
        if (w.addr == addr) {
            err = "地址已存在";
            return false;
        }
    }
    wallets.push_back({alias, chain, addr});

    std::string blob = BlobFrom(wallets);
    if (!SaveBlob(blob)) {
        err = "保存失败（NVS 空间不足）";
        return false;
    }
    return true;
}

bool RemoveWallet(const std::string& addr) {
    auto wallets = ParseWallets(LoadBlob());
    size_t before = wallets.size();
    wallets.erase(std::remove_if(wallets.begin(), wallets.end(),
                                 [&addr](const Wallet& w) { return w.addr == addr; }),
                  wallets.end());
    if (wallets.size() == before) {
        return false;
    }
    if (!SaveBlob(BlobFrom(wallets))) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_balances.erase(addr);
    return true;
}

std::string CachedBalance(const std::string& addr) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_balances.find(addr);
    if (it != g_balances.end()) return it->second;
    // 从 NVS 缓存恢复
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        std::string blob = NvsGet(kBalCacheKey, 2048);
        cJSON* root = cJSON_Parse(blob.c_str());
        if (root != nullptr) {
            for (cJSON* e = root->child; e != nullptr; e = e->next) {
                if (cJSON_IsString(e) && e->valuestring) g_balances[e->string] = e->valuestring;
            }
            cJSON_Delete(root);
        }
        it = g_balances.find(addr);
        if (it != g_balances.end()) return it->second;
    }
    return "";
}

bool RefreshBalances() {
    // 只刷新 BTC；EVM 各链由 RefreshEvmBalances() 一次批量拿
    auto wallets = ParseWallets(LoadBlob());
    bool all_ok = true;
    for (const auto& w : wallets) {
        if (w.chain != "BTC") {
            continue;
        }
        std::string balance;
        if (!FetchBtcBalance(w.addr, balance)) {
            all_ok = false;
            continue;
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_balances[w.addr] = balance;
    }
    if (all_ok) {
        std::lock_guard<std::mutex> lock(g_mutex);
        cJSON* root = cJSON_CreateObject();
        for (const auto& kv : g_balances) {
            cJSON_AddStringToObject(root, kv.first.c_str(), kv.second.c_str());
        }
        char* text = cJSON_PrintUnformatted(root);
        if (text != nullptr) { NvsSet(kBalCacheKey, text); cJSON_free(text); }
        cJSON_Delete(root);
    }
    return all_ok;
}

std::string WalletsJson() {
    cJSON* root = cJSON_CreateArray();
    for (const auto& w : ParseWallets(LoadBlob())) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "alias", w.alias.c_str());
        cJSON_AddStringToObject(item, "chain", w.chain.c_str());
        cJSON_AddStringToObject(item, "addr", w.addr.c_str());
        cJSON_AddStringToObject(item, "balance", CachedBalance(w.addr).c_str());
        cJSON_AddItemToArray(root, item);
    }
    char* text = cJSON_PrintUnformatted(root);
    std::string json = text != nullptr ? text : "[]";
    cJSON_free(text);
    cJSON_Delete(root);
    return json;
}

std::string PortfolioJson() {
    // AI 只能看到别名/链/币种/余额，不含地址、不含法币。
    cJSON* root = cJSON_CreateArray();
    for (const auto& h : Holdings()) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "alias", h.alias.c_str());
        cJSON_AddStringToObject(item, "chain", h.chain.c_str());
        cJSON_AddStringToObject(item, "symbol", h.symbol.c_str());
        cJSON_AddStringToObject(item, "balance", h.amount.c_str());
        cJSON_AddItemToArray(root, item);
    }
    char* text = cJSON_PrintUnformatted(root);
    std::string json = text != nullptr ? text : "[]";
    cJSON_free(text);
    cJSON_Delete(root);
    return json;
}

void SelfCheck() {
#ifndef NDEBUG
    assert(IsEthAddr("0x0000000000000000000000000000000000000000"));
    assert(!IsEthAddr("0x123"));
    assert(!IsEthAddr("bc1qcr6zdqzqsqu9dh9fr8899p59m4cq4xjl3aepmr"));
    assert(IsBtcAddr("bc1qcr6zdqzqsqu9dh9fr8899p59m4cq4xjl3aepmr"));
    assert(IsBtcAddr("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2"));
    assert(!IsBtcAddr("0x0000000000000000000000000000000000000000"));
    assert(!IsBtcAddr("1BvBMSEYstWetqTFn5Au4m4GFg7xJaNVN2/../x"));
    assert(FormatUnits("1234567890000000000", 18) == "1.23456789");
    assert(FormatUnits("5836675537153508116", 18) == "5.83667553");
    assert(FormatUnits("0", 8) == "0.00");
    assert(FormatUnits("abc", 8) == "0");
    assert(HexToDecimal("0xde0b6b3a7640000") == "1000000000000000000");
    assert(HexToDecimal("0x") == "0");
    assert(FormatUnits(HexToDecimal("0xde0b6b3a7640000"), 18) == "1.00");
#endif
}

}  // namespace web3
