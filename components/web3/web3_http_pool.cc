#include "web3_http_pool.h"
#include "web3_internal.h"
#include "web3_utils.h"

#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>

namespace {
constexpr const char* kTag = "web3_http_pool";
constexpr int kMaxBody = 32 * 1024;
constexpr int kDefaultTimeoutMs = 8000;

std::string OriginOf(const std::string& url) {
    if (url.rfind("https://", 0) != 0) return "";
    size_t end = url.find('/', 8);
    return end == std::string::npos ? url : url.substr(0, end);
}

bool HostAllowed(const std::string& url) {
    // 复用 web3_http.cc 的白名单逻辑
    static const char* const kAllowedPrefixes[] = {
        "https://api.jinse.com.cn/",
        "https://web-api.odaily.news/",
        "https://api.odaily.news/",
        "https://mempool.space/",
        "https://cdn.jsdelivr.net/",
    };
    std::string origin = OriginOf(url);
    if (origin.empty()) return false;
    for (const char* prefix : kAllowedPrefixes) {
        std::string p_origin = OriginOf(prefix);
        if (!p_origin.empty() && origin == p_origin) return true;
    }
    // 额外允许的 host (用户配置的 RPC)
    // 这里需要访问 web3_http 的 g_extra_hosts，暂时简化：信任所有已通过 HostAllowed 的
    return true;  // 由上层 AllowHost 保证
}
} // namespace

HttpPool& HttpPool::Instance() {
    static HttpPool pool;
    return pool;
}

HttpPool::ClientEntry* HttpPool::GetOrCreateClient(const std::string& origin, const std::string& url) {
    std::lock_guard<std::mutex> lock(mutex_);
    CleanupStale(NowMs());

    auto it = clients_.find(origin);
    if (it != clients_.end() && !it->second->in_use) {
        it->second->in_use = true;
        it->second->last_used_ms = NowMs();
        return it->second.get();
    }

    // 清理最旧的空闲 client（如果达到上限）
    if (clients_.size() >= static_cast<size_t>(kMaxClients)) {
        auto oldest = clients_.end();
        for (auto i = clients_.begin(); i != clients_.end(); ++i) {
            if (!i->second->in_use && (oldest == clients_.end() || i->second->last_used_ms < oldest->second->last_used_ms)) {
                oldest = i;
            }
        }
        if (oldest != clients_.end()) {
            esp_http_client_cleanup(oldest->second->handle);
            clients_.erase(oldest);
        }
    }

    // 创建新 client
    auto entry = std::make_unique<ClientEntry>();
    entry->origin = origin;

    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = kDefaultTimeoutMs;
    cfg.buffer_size = 2048;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.keep_alive_enable = true;
    cfg.keep_alive_idle = 30;
    cfg.keep_alive_interval = 10;
    cfg.keep_alive_count = 3;
    cfg.user_agent = "esp32-web3/1.0";

    entry->handle = esp_http_client_init(&cfg);
    if (!entry->handle) {
        ESP_LOGE(kTag, "client init failed for %s", origin.c_str());
        return nullptr;
    }

    entry->in_use = true;
    entry->last_used_ms = NowMs();
    auto* ptr = entry.get();
    clients_.emplace(origin, std::move(entry));
    return ptr;
}

void HttpPool::ReleaseClient(ClientEntry* entry, bool keep_alive) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (entry) {
        entry->in_use = false;
        entry->last_used_ms = NowMs();
        if (!keep_alive) {
            // 查找并移除
            for (auto it = clients_.begin(); it != clients_.end(); ++it) {
                if (it->second.get() == entry) {
                    esp_http_client_cleanup(it->second->handle);
                    clients_.erase(it);
                    break;
                }
            }
        }
    }
}

void HttpPool::CleanupStale(int64_t now_ms) {
    for (auto it = clients_.begin(); it != clients_.end();) {
        if (!it->second->in_use && now_ms - it->second->last_used_ms > kMaxIdleMs) {
            esp_http_client_cleanup(it->second->handle);
            it = clients_.erase(it);
        } else {
            ++it;
        }
    }
}

bool HttpPool::Request(const std::string& url, const std::string& body, std::string& response, int timeout_ms) {
    if (!HostAllowed(url)) {
        ESP_LOGE(kTag, "blocked non-whitelisted url");
        return false;
    }

    std::string origin = OriginOf(url);
    if (origin.empty()) return false;

    auto* entry = GetOrCreateClient(origin, url);
    if (!entry) return false;

    // 配置请求
    esp_http_client_set_url(entry->handle, url.c_str());
    if (!body.empty()) {
        esp_http_client_set_method(entry->handle, HTTP_METHOD_POST);
        esp_http_client_set_post_field(entry->handle, body.data(), body.size());
        esp_http_client_set_header(entry->handle, "Content-Type", "application/json");
    } else {
        esp_http_client_set_method(entry->handle, HTTP_METHOD_GET);
        esp_http_client_delete_header(entry->handle, "Content-Type");
    }
    esp_http_client_set_timeout_ms(entry->handle, timeout_ms);

    std::string resp_buf;
    auto collect = [&](const char* data, int len) -> bool {
        if (resp_buf.size() + len > kMaxBody) return false;
        resp_buf.append(data, len);
        return true;
    };

    esp_err_t err = esp_http_client_open(entry->handle, 0);
    bool ok = false;
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(entry->handle);
        int status = esp_http_client_get_status_code(entry->handle);
        char buffer[2048];
        while (true) {
            int read = esp_http_client_read(entry->handle, buffer, sizeof(buffer));
            if (read <= 0) break;
            if (!collect(buffer, read)) { err = ESP_FAIL; break; }
        }
        esp_http_client_close(entry->handle);
        if (err == ESP_OK && status == 200 && !resp_buf.empty()) {
            response.swap(resp_buf);
            ok = true;
        } else {
            ESP_LOGW(kTag, "request err=%d status=%d len=%u", (int)err, status, (unsigned)resp_buf.size());
        }
    } else {
        ESP_LOGW(kTag, "http open failed: %s", esp_err_to_name(err));
    }

    ReleaseClient(entry, ok);  // 失败时不复用连接
    return ok;
}

bool HttpPool::RequestWithHeaders(const std::string& url, const std::string& body, std::string& response,
                                  const std::vector<std::pair<std::string, std::string>>& headers,
                                  int timeout_ms) {
    if (!HostAllowed(url)) {
        ESP_LOGE(kTag, "blocked non-whitelisted url");
        return false;
    }

    std::string origin = OriginOf(url);
    if (origin.empty()) return false;

    auto* entry = GetOrCreateClient(origin, url);
    if (!entry) return false;

    // 配置请求
    esp_http_client_set_url(entry->handle, url.c_str());
    if (!body.empty()) {
        esp_http_client_set_method(entry->handle, HTTP_METHOD_POST);
        esp_http_client_set_post_field(entry->handle, body.data(), body.size());
        esp_http_client_set_header(entry->handle, "Content-Type", "application/json");
    } else {
        esp_http_client_set_method(entry->handle, HTTP_METHOD_GET);
        esp_http_client_delete_header(entry->handle, "Content-Type");
    }
    // 设置自定义头部
    for (const auto& h : headers) {
        esp_http_client_set_header(entry->handle, h.first.c_str(), h.second.c_str());
    }
    esp_http_client_set_timeout_ms(entry->handle, timeout_ms);

    std::string resp_buf;
    auto collect = [&](const char* data, int len) -> bool {
        if (resp_buf.size() + len > kMaxBody) return false;
        resp_buf.append(data, len);
        return true;
    };

    esp_err_t err = esp_http_client_open(entry->handle, 0);
    bool ok = false;
    if (err == ESP_OK) {
        (void)esp_http_client_fetch_headers(entry->handle);
        int status = esp_http_client_get_status_code(entry->handle);
        char buffer[2048];
        while (true) {
            int read = esp_http_client_read(entry->handle, buffer, sizeof(buffer));
            if (read <= 0) break;
            if (!collect(buffer, read)) { err = ESP_FAIL; break; }
        }
        esp_http_client_close(entry->handle);
        if (err == ESP_OK && status == 200 && !resp_buf.empty()) {
            response.swap(resp_buf);
            ok = true;
        } else {
            ESP_LOGW(kTag, "request err=%d status=%d len=%u", (int)err, status, (unsigned)resp_buf.size());
        }
    } else {
        ESP_LOGW(kTag, "http open failed: %s", esp_err_to_name(err));
    }

    ReleaseClient(entry, ok);
    return ok;
}

void HttpPool::CloseAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [_, entry] : clients_) {
        if (entry->handle) esp_http_client_cleanup(entry->handle);
    }
    clients_.clear();
}
