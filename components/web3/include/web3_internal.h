#ifndef WEB3_INTERNAL_H
#define WEB3_INTERNAL_H

#include <string>
#include <vector>

#include "web3.h"

// 组件内部接口。AI 侧只能看到 web3.h 里的只读快照。
namespace web3 {

// 只允许白名单域名，带强制 User-Agent 与 32KB 上限。
bool HttpGet(const std::string& url, std::string& body);
bool HttpPost(const std::string& url, const std::string& body, std::string& resp);
// 带自定义头部的请求
bool HttpRequestWithHeaders(const std::string& url, const std::string& body, std::string& response,
                            const std::vector<std::pair<std::string, std::string>>& headers,
                            int timeout_ms = 8000);
// 把用户配置过的 RPC origin 加入运行时白名单（只接受 https）。
void AllowHost(const std::string& url);

// NVS 通用帮助：namespace 固定 web3，key 由调用方给。
std::string NvsGet(const char* key, size_t max_len);
bool NvsSet(const char* key, const std::string& blob);

// 十进制字符串移位小数（wei/sats 最长 40 位，避免 uint64 溢出）
std::string FormatUnits(const std::string& digits, int decimals);
std::string HexToDecimal(const std::string& hex);

// 钱包：NVS 单条 blob
struct WalletInfo {
    std::string alias;
    std::string chain;  // BTC / ETH
    std::string addr;
};
std::vector<WalletInfo> GetWallets();
bool AddWallet(const std::string& alias, const std::string& addr, std::string& err);
bool RemoveWallet(const std::string& addr);
std::string CachedBalance(const std::string& addr);  // BTC 余额
bool RefreshBalances();

std::string WalletsJson();  // 含地址，仅本地管理页与屏幕使用

// 新闻：RAM 缓存 + 播报
struct NewsItem {
    std::string source;
    std::string id;
    std::string text;
    int64_t publish_ms = 0;  // 新闻发布时间戳(ms)，用于端到端延迟测量
};
bool RefreshNews();
std::string NewsJson();
std::vector<NewsItem> ConsumePendingNews();  // 返回并清空待播报的新条目
std::string BuildNewsDigest(const std::vector<NewsItem>& items, size_t max_items);
NewsBroadcastConfig LoadNewsBroadcastConfig();
bool SaveNewsBroadcastConfig(const NewsBroadcastConfig& cfg);
void NotifyNewsText(const std::string& text, bool high_priority, int64_t publish_ms = 0);

// EVM 多链：RPC + 代币配置与余额
struct RpcConfig {
    std::string name;
    std::string url;  // 可含 {key}
    std::string key;
    std::string symbol;  // 原生币符号
    std::string cg;      // 原生币的 CoinGecko id
    int chain_id = 0;
    bool enabled = true;
};
struct TokenConfig {
    std::string rpc;
    std::string addr;
    std::string symbol;
    std::string cg;  // 空 = 自定义代币，没有价格
    int decimals = 18;
    bool preset = false;
};
bool RefreshEvmBalances();
std::vector<std::string> CollectCoinIds();
std::string EvmConfigJson();
bool AddRpc(const std::string& name, const std::string& url, const std::string& key,
            const std::string& symbol, std::string& err);
bool RemoveRpc(const std::string& name);
bool SetRpcEnabled(const std::string& name, bool enabled);
bool SetPresetToken(const std::string& rpc, const std::string& symbol, bool enabled, std::string& err);
bool AddCustomToken(const std::string& rpc, const std::string& addr, const std::string& symbol,
                    const std::string& decimals, std::string& err);
bool RemoveToken(const std::string& rpc, const std::string& addr);

// 价格：仅 CoinGecko（支持镜像/代理）
const char* PriceSource();
std::string CoinGeckoBaseUrl();
bool SetPriceSource(const std::string& source, const std::string& cg_base, std::string& err);
bool RefreshPrices();
bool PriceOf(const std::string& coin, double& price, double& change);
std::vector<double> PriceHistory7d(const std::string& coin);
bool Has24hHistory(const std::string& coin);

// TTS
bool TtsSynthesizeOgg(const std::string& text, const std::string& voice, int speed,
                      std::string& ogg_out, std::string& err);

// 屏幕
int ScreenPageSec();
bool SetScreenPageSec(int sec, std::string& err);

// 后台任务
void StartBackgroundTask();
void RequestRefresh();

// debug 构建下的一次性自检
void SelfCheck();

}  // namespace web3

#endif  // WEB3_INTERNAL_H
