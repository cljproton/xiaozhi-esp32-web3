#ifndef WEB3_UTILS_H
#define WEB3_UTILS_H

#include <string>
#include <vector>
#include <cstdint>
#include <functional>
#include <memory>

// ESP-IDF includes needed for inline functions
#include <nvs.h>
#include <esp_timer.h>
#include <time.h>
#include <cJSON.h>

// ===== String utilities =====
inline std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline std::string Upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
inline bool IsHex(const std::string& s) {
    if (s.size() < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return false;
    for (size_t i = 2; i < s.size(); ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}
inline std::string LowerHex(const std::string& s) { return Lower(s); }

// ===== Hex parsing =====
// 解析十六进制为 uint64_t（取低 64 位，足够价格使用）
bool ParseU64Hex(const std::string& hex, uint64_t& out);
bool ParseI64Hex(const std::string& hex, int64_t& out);
// 解析任意长度十六进制，返回字符串形式的十进制（用于大整数显示/调试）
std::string ParseHexToDec(const std::string& hex);

// ===== ABI encoding helpers =====
inline std::string PadWord(const std::string& v) {
    std::string h = v;
    if (h.size() > 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) h = h.substr(2);
    while (h.size() < 64) h = "0" + h;
    return h;
}
inline std::string PadInt(unsigned long long v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx", v);
    return std::string(48, '0') + buf;
}

// ===== JSON RAII wrapper =====
struct JsonGuard {
    cJSON* root = nullptr;
    explicit JsonGuard(cJSON* r = nullptr) : root(r) {}
    ~JsonGuard() { if (root) cJSON_Delete(root); }
    JsonGuard(JsonGuard&& o) noexcept : root(o.root) { o.root = nullptr; }
    JsonGuard& operator=(JsonGuard&& o) noexcept {
        if (root) cJSON_Delete(root);
        root = o.root; o.root = nullptr; return *this;
    }
    cJSON* get() const { return root; }
    cJSON* release() { cJSON* r = root; root = nullptr; return r; }
    operator bool() const { return root != nullptr; }
};
inline JsonGuard JsonParse(const char* str) { return JsonGuard(cJSON_Parse(str)); }

// ===== NVS RAII namespace =====
namespace nvs {
    class Handle {
        nvs_handle_t h_ = 0;
        bool open_ = false;
    public:
        Handle() = default;
        explicit Handle(const char* ns, nvs_open_mode mode) { open(ns, mode); }
        ~Handle() { if (open_) nvs_close(h_); }
        Handle(Handle&& o) noexcept : h_(o.h_), open_(o.open_) { o.open_ = false; }
        Handle& operator=(Handle&& o) noexcept {
            if (open_) nvs_close(h_);
            h_ = o.h_; open_ = o.open_; o.open_ = false; return *this;
        }
        bool open(const char* ns, nvs_open_mode mode) {
            if (open_) nvs_close(h_);
            open_ = (nvs_open(ns, mode, &h_) == ESP_OK);
            return open_;
        }
        esp_err_t get_str(const char* key, char* out, size_t* len) const {
            return open_ ? nvs_get_str(h_, key, out, len) : ESP_ERR_INVALID_STATE;
        }
        esp_err_t get_blob(const char* key, void* out, size_t* len) const {
            return open_ ? nvs_get_blob(h_, key, out, len) : ESP_ERR_INVALID_STATE;
        }
        esp_err_t set_str(const char* key, const char* val) const {
            return open_ ? nvs_set_str(h_, key, val) : ESP_ERR_INVALID_STATE;
        }
        esp_err_t set_blob(const char* key, const void* val, size_t len) const {
            return open_ ? nvs_set_blob(h_, key, val, len) : ESP_ERR_INVALID_STATE;
        }
        esp_err_t commit() const { return open_ ? nvs_commit(h_) : ESP_ERR_INVALID_STATE; }
        esp_err_t erase(const char* key) const { return open_ ? nvs_erase_key(h_, key) : ESP_ERR_INVALID_STATE; }
        explicit operator bool() const { return open_; }
        nvs_handle_t native() const { return h_; }
    };

    inline std::string GetStr(const char* ns, const char* key, size_t max_len = 1024) {
        Handle h(ns, NVS_READONLY);
        if (!h) return "";
        size_t len = 0;
        if (h.get_str(key, nullptr, &len) != ESP_OK || len == 0 || len > max_len) return "";
        std::string buf(len, '\0');
        if (h.get_str(key, &buf[0], &len) != ESP_OK) return "";
        buf.resize(len);
        return buf;
    }
    inline bool SetStr(const char* ns, const char* key, const std::string& val) {
        Handle h(ns, NVS_READWRITE);
        if (!h) return false;
        return h.set_str(key, val.c_str()) == ESP_OK && h.commit() == ESP_OK;
    }
    inline std::string GetBlob(const char* ns, const char* key, size_t max_len = 8192) {
        Handle h(ns, NVS_READONLY);
        if (!h) return "";
        size_t len = 0;
        if (h.get_blob(key, nullptr, &len) != ESP_OK || len == 0 || len > max_len) return "";
        std::string buf(len, '\0');
        if (h.get_blob(key, &buf[0], &len) != ESP_OK) return "";
        buf.resize(len);
        return buf;
    }
    inline bool SetBlob(const char* ns, const char* key, const void* data, size_t len) {
        Handle h(ns, NVS_READWRITE);
        if (!h) return false;
        return h.set_blob(key, data, len) == ESP_OK && h.commit() == ESP_OK;
    }
} // namespace nvs

// ===== Time utilities =====
inline bool IsTimeSynced(uint32_t threshold = 1700000000U) {
    return static_cast<uint32_t>(time(nullptr)) > threshold;
}
inline uint32_t NowSec() { return static_cast<uint32_t>(time(nullptr)); }
inline int64_t NowMs() { return esp_timer_get_time() / 1000; }

// ===== Pow10 helper =====
inline double Pow10(int n) {
    double v = 1.0;
    for (int i = 0; i < (n < 0 ? -n : n); ++i) v *= 10.0;
    return n < 0 ? 1.0 / v : v;
}

#endif // WEB3_UTILS_H
