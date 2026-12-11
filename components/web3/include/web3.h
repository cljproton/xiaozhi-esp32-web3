#ifndef WEB3_H
#define WEB3_H

#include <functional>
#include <string>
#include <vector>

// 只读钱包 + 新闻快照。设备上不保存任何私钥、助记词。
// RPC 的 API key 只存在 NVS，仅用于本机出网，不进任何 AI 上下文。
namespace web3 {

// 启动本地管理页与后台刷新任务。幂等，必须在 NVS 初始化之后调用。
void Start();

// 供 MCP 使用的快照：别名 + 链 + 币种 + 余额，不含地址、不含法币估值。
std::string PortfolioJson();

// 供 MCP 使用的快照：新闻来源 + 标题，仅内存缓存。
std::string MarketBriefJson();

// 屏幕用的一行持仓
struct Holding {
    std::string alias;
    std::string address; // 钱包地址（仅用于屏幕分组，不进 AI）
    std::string chain;   // 链标签
    std::string symbol;  // 币种
    std::string coin_id; // 内部价格ID（如 bitcoin），仅用于本地走势
    std::string amount;  // 币本位数量
    double fiat = 0;     // 法币估值，仅 has_price 为真时有效
    double change = 0;   // 24 小时涨跌 %
    bool has_price = false;
};

std::vector<Holding> Holdings();

// 过去 7 天价格采样（USD），用于屏幕走势图；无数据返回空
std::vector<double> PriceHistory7d(const std::string& coin);
bool Has24hHistory(const std::string& coin);

// 法币：usd / cny / eur
const char* FiatCode();
const char* FiatSymbol();

// 语言：zh / en
const char* LangCode();
bool SetLang(const std::string& lang, std::string& err);
bool SetFiat(const std::string& code, std::string& err);

// 行情仅使用 CoinGecko；cg_base 为空使用官方 CoinGecko
const char* PriceSource();
std::string CoinGeckoBaseUrl();
bool SetPriceSource(const std::string& source, const std::string& cg_base, std::string& err);

// 管理页配对码。用户改过之后 ScreenPin() 返回空串，屏幕不再展示。
std::string ScreenPin();
bool PinIsCustom();
bool SetPin(const std::string& pin, std::string& err);

// 屏幕翻页间隔（秒），默认 5，范围 2~30
int ScreenPageSec();
bool SetScreenPageSec(int sec, std::string& err);

// 涨跌颜色（0xRRGGBB），默认涨 0x7CFF8A / 跌 0xFF6F6A
uint32_t UpColor();
uint32_t DownColor();
bool SetColors(uint32_t up, uint32_t down, std::string& err);

// 新闻语音播报配置（Edge TTS，无需密钥）
struct NewsBroadcastConfig {
    bool realtime_enabled = false;
    int poll_sec = 120;
    bool digest_enabled = false;
    int digest_min = 60;
    std::string voice = "zh-CN-XiaoxiaoNeural";
    int speed = 0;  // -50..+50
};
NewsBroadcastConfig GetNewsBroadcastConfig();
bool SetNewsBroadcastConfig(const NewsBroadcastConfig& cfg, std::string& err);

// 有新新闻需要朗读时回调（由 web3_sync 任务触发；回调应自行异步/排队）
void SetNewsSpeaker(std::function<void(const std::string& text, bool high_priority, int64_t publish_ms)> cb);

// 把文本合成为 OGG/Opus（Edge TTS）。供主侧桥接调用。
bool SynthesizeNewsSpeech(const std::string& text, const std::string& voice, int speed, std::string& audio, std::string& err);

}  // namespace web3

#endif  // WEB3_H
