#include "web3_internal.h"

#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>

#include <mutex>
#include <vector>

namespace {

constexpr int kMaxBody = 32 * 1024;
constexpr int kMaxRequest = 32 * 1024;
constexpr const char* kTag = "web3_http";

// 固定白名单：AI 无法让设备访问这些之外的主机
const char* const kAllowedPrefixes[] = {
    "https://api.jinse.com.cn/",
    "https://web-api.odaily.news/",
    "https://mempool.space/",
    "https://cdn.jsdelivr.net/",
};

// 用户在管理页配置的 RPC。只接受 https，且只在配置过的 origin 上放行。
std::mutex g_host_mutex;
std::vector<std::string> g_extra_hosts;

std::string OriginOf(const std::string& url) {
    if (url.rfind("https://", 0) != 0) {
        return "";
    }
    size_t end = url.find('/', 8);
    return end == std::string::npos ? url : url.substr(0, end);
}

bool HostAllowed(const std::string& url) {
    for (const char* prefix : kAllowedPrefixes) {
        if (url.rfind(prefix, 0) == 0) {
            return true;
        }
    }
    std::string origin = OriginOf(url);
    if (origin.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_host_mutex);
    for (const auto& allowed : g_extra_hosts) {
        if (origin == allowed) {
            return true;
        }
    }
    return false;
}

// 复用同一个 client 保持 TLS 连接：每次重建连接要 8-12 秒（国内访问境外 RPC）
std::mutex g_client_mutex;
esp_http_client_handle_t g_client = nullptr;
std::string g_client_origin;
std::string* g_body = nullptr;  // 当前请求的响应缓冲，受 g_client_mutex 保护

esp_err_t OnHttpEvent(esp_http_client_event_t* ev) {
    if (ev->event_id != HTTP_EVENT_ON_DATA || g_body == nullptr) {
        return ESP_OK;
    }
    if (g_body->size() + static_cast<size_t>(ev->data_len) > kMaxBody) {
        return ESP_FAIL;
    }
    g_body->append(static_cast<char*>(ev->data), ev->data_len);
    return ESP_OK;
}

bool Request(const std::string& url, const std::string& request_body, std::string& response) {
    if (!HostAllowed(url)) {
        ESP_LOGE(kTag, "blocked non-whitelisted url");
        return false;
    }
    response.clear();

    std::string origin = OriginOf(url);
    std::lock_guard<std::mutex> lock(g_client_mutex);
    if (g_client == nullptr || origin != g_client_origin) {
        if (g_client != nullptr) {
            esp_http_client_cleanup(g_client);
            g_client = nullptr;
        }
        esp_http_client_config_t cfg = {};
        cfg.url = url.c_str();
        cfg.timeout_ms = 8000;
        cfg.buffer_size = 2048;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.event_handler = OnHttpEvent;
        cfg.keep_alive_enable = true;
        // 金色财经对空 User-Agent 返回 200 + 空 body，必须显式设置
        cfg.user_agent = "esp32-web3/1.0";
        g_client = esp_http_client_init(&cfg);
        if (g_client == nullptr) {
            ESP_LOGE(kTag, "client init failed");
            return false;
        }
        g_client_origin = origin;
    }

    esp_http_client_set_url(g_client, url.c_str());
    if (!request_body.empty()) {
        esp_http_client_set_method(g_client, HTTP_METHOD_POST);
        esp_http_client_set_post_field(g_client, request_body.data(), request_body.size());
        esp_http_client_set_header(g_client, "Content-Type", "application/json");
    } else {
        esp_http_client_set_method(g_client, HTTP_METHOD_GET);
    }

    g_body = &response;
    esp_err_t err = esp_http_client_perform(g_client);
    int status = esp_http_client_get_status_code(g_client);
    g_body = nullptr;

    // 报错里不带 url：RPC 地址可能含 key
    if (err != ESP_OK || status != 200 || response.empty()) {
        ESP_LOGW(kTag, "request -> err=%d status=%d len=%u", (int)err, status, (unsigned)response.size());
        response.clear();
        // 连接可能已坏，丢弃缓存让下次重建
        esp_http_client_cleanup(g_client);
        g_client = nullptr;
        g_client_origin.clear();
        return false;
    }
    return true;
}

}  // namespace

namespace web3 {

void AllowHost(const std::string& url) {
    std::string origin = OriginOf(url);
    if (origin.empty()) {
        ESP_LOGW(kTag, "ignore non-https rpc host");
        return;
    }
    std::lock_guard<std::mutex> lock(g_host_mutex);
    for (const auto& existing : g_extra_hosts) {
        if (existing == origin) {
            return;
        }
    }
    g_extra_hosts.push_back(origin);
}

bool HttpGet(const std::string& url, std::string& body) {
    return Request(url, "", body);
}

bool HttpPost(const std::string& url, const std::string& body, std::string& resp) {
    if (body.size() > kMaxRequest) {
        return false;
    }
    return Request(url, body, resp);
}

}  // namespace web3
