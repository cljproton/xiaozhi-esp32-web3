#include "web3_internal.h"
#include "web3_http_pool.h"

#include <esp_log.h>

namespace {
constexpr const char* kTag = "web3_http";
} // namespace

namespace web3 {

void AllowHost(const std::string& url) {
    // 额外允许的 host 由 HttpPool 内部通过 HostAllowed 处理
    // 这里保留接口兼容性，实际白名单在 HttpPool::HostAllowed 中定义
    (void)url;
}

bool HttpGet(const std::string& url, std::string& body) {
    return HttpPool::Instance().Request(url, "", body);
}

bool HttpPost(const std::string& url, const std::string& body, std::string& resp) {
    return HttpPool::Instance().Request(url, body, resp);
}

bool HttpRequestWithHeaders(const std::string& url, const std::string& body, std::string& response,
                            const std::vector<std::pair<std::string, std::string>>& headers,
                            int timeout_ms) {
    return HttpPool::Instance().RequestWithHeaders(url, body, response, headers, timeout_ms);
}

} // namespace web3
