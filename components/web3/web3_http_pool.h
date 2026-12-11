#ifndef WEB3_HTTP_POOL_H
#define WEB3_HTTP_POOL_H

#include <string>
#include <vector>
#include <utility>
#include <mutex>
#include <unordered_map>
#include <memory>
#include "esp_http_client.h"

// HTTP 连接池：按 origin 维护可复用的 client，支持 Keep-Alive
class HttpPool {
public:
    static HttpPool& Instance();

    // 执行请求（同步阻塞，内部复用连接）
    bool Request(const std::string& url, const std::string& body, std::string& response,
                 int timeout_ms = 8000);
    // 带自定义头部的请求
    bool RequestWithHeaders(const std::string& url, const std::string& body, std::string& response,
                            const std::vector<std::pair<std::string, std::string>>& headers,
                            int timeout_ms = 8000);

    // 关闭所有连接（如网络切换时）
    void CloseAll();

private:
    HttpPool() = default;
    ~HttpPool() { CloseAll(); }
    HttpPool(const HttpPool&) = delete;
    HttpPool& operator=(const HttpPool&) = delete;

    struct ClientEntry {
        esp_http_client_handle_t handle = nullptr;
        std::string origin;
        int64_t last_used_ms = 0;
        bool in_use = false;
    };

    ClientEntry* GetOrCreateClient(const std::string& origin, const std::string& url);
    void ReleaseClient(ClientEntry* entry, bool keep_alive);
    void CleanupStale(int64_t now_ms);

    std::mutex mutex_;
    std::unordered_map<std::string, std::unique_ptr<ClientEntry>> clients_;  // origin -> client
    static constexpr int64_t kMaxIdleMs = 60000;  // 60s 空闲回收
    static constexpr int kMaxClients = 8;
};

#endif // WEB3_HTTP_POOL_H
