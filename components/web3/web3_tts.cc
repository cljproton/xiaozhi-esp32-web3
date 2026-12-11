#include "web3_internal.h"

#include <esp_crt_bundle.h>
#include <esp_log.h>
#include <esp_sntp.h>
#include <esp_random.h>
#include <esp_websocket_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

extern "C" void edge_token_v2(uint64_t unix_time, char* out, size_t out_len);

namespace {

constexpr const char* kTag = "web3_tts";
// 音频缓冲可到数 MB：大块 malloc 会落在 PSRAM（CONFIG_SPIRAM_USE_MALLOC）
constexpr size_t kMaxOggBytes = 4 * 1024 * 1024;
constexpr int kConnectTimeoutMs = 10000;
constexpr int kReadTimeoutMs = 180000;

std::string MakeUuid4Hex() {
    uint8_t b[16];
    for (int i = 0; i < 16; ++i) {
        b[i] = static_cast<uint8_t>(esp_random());
    }
    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (int i = 0; i < 16; ++i) {
        out.push_back(kHex[b[i] >> 4]);
        out.push_back(kHex[b[i] & 0x0F]);
    }
    return out;
}

std::string MakeUuid4HexUpper() {
    std::string out = MakeUuid4Hex();
    for (auto& c : out) {
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string XmlEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        switch (c) {
            case '&':
                out += "&amp;";
                break;
            case '<':
                out += "&lt;";
                break;
            case '>':
                out += "&gt;";
                break;
            case '"':
                out += "&quot;";
                break;
            case '\'':
                out += "&apos;";
                break;
            case '\n':
            case '\r':
            case '\t':
                out.push_back(' ');
                break;
            default:
                out.push_back(c);
                break;
        }
    }
    return out;
}

std::string JsDateString() {
    time_t now = time(nullptr);
    struct tm tm_utc = {};
    gmtime_r(&now, &tm_utc);
    char buf[96];
    static const char* days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* mons[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    snprintf(buf, sizeof(buf),
             "%s %s %02d %d %02d:%02d:%02d GMT+0000 (Coordinated Universal Time)",
             days[tm_utc.tm_wday % 7], mons[tm_utc.tm_mon % 12], tm_utc.tm_mday,
             tm_utc.tm_year + 1900, tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    return buf;
}

std::string FullVoiceName(const std::string& voice) {
    size_t d1 = voice.find('-');
    if (d1 == std::string::npos) {
        return voice;
    }
    size_t d2 = voice.find('-', d1 + 1);
    if (d2 == std::string::npos) {
        return voice;
    }
    return "Microsoft Server Speech Text to Speech Voice (" + voice.substr(0, d2) + ", " +
           voice.substr(d2 + 1) + ")";
}

std::string MakeSsml(const std::string& text, const std::string& voice, int speed) {
    char rate[16];
    snprintf(rate, sizeof(rate), "%+d%%", speed);
    std::string escaped = XmlEscape(text);
    return "<speak version='1.0' xmlns='http://www.w3.org/2001/10/synthesis' xml:lang='en-US'>"
           "<voice name='" +
           FullVoiceName(voice) + "'><prosody pitch='+0Hz' rate='" + rate + "' volume='+0%'>" +
           escaped + "</prosody></voice></speak>";
}

struct Ctx {
    std::string audio;
    bool connected = false;
    bool done = false;
    bool turn_end = false;
};

void EventHandler(void* arg, esp_event_base_t, int32_t event, void* data) {
    auto* ctx = static_cast<Ctx*>(arg);
    if (event == WEBSOCKET_EVENT_CONNECTED) {
        ctx->connected = true;
        ESP_LOGI(kTag, "WebSocket connected");
        return;
    }
    if (event == WEBSOCKET_EVENT_DISCONNECTED) {
        ESP_LOGI(kTag, "WebSocket disconnected");
        ctx->done = true;
        return;
    }
    if (event == WEBSOCKET_EVENT_ERROR) {
        auto* ev = static_cast<esp_websocket_event_data_t*>(data);
        if (ev != nullptr) {
            ESP_LOGE(kTag, "WebSocket error: type=%d tls=0x%x stack=%d",
                     (int)ev->error_handle.error_type,
                     (unsigned)ev->error_handle.esp_tls_last_esp_err,
                     ev->error_handle.esp_tls_stack_err);
        } else {
            ESP_LOGE(kTag, "WebSocket error");
        }
        ctx->done = true;
        return;
    }
    if (event == WEBSOCKET_EVENT_CLOSED) {
        auto* ev = static_cast<esp_websocket_event_data_t*>(data);
        ESP_LOGI(kTag, "WebSocket closed: code=%d",
                 ev ? ev->close_status_code : -1);
        ctx->done = true;
        return;
    }
    if (event == WEBSOCKET_EVENT_DATA) {
        auto* ev = static_cast<esp_websocket_event_data_t*>(data);
        if (ev == nullptr || ev->data_len <= 0) {
            return;
        }
        if (ev->op_code == WS_TRANSPORT_OPCODES_TEXT) {
            std::string msg(ev->data_ptr, ev->data_len);
            // 打印服务端响应，便于定位错误
            size_t cut = msg.find("\r\n\r\n");
            std::string head = cut == std::string::npos ? msg : msg.substr(0, cut + 4);
            ESP_LOGI(kTag, "ws text: %.*s", (int)std::min<size_t>(head.size(), 300), head.c_str());
            if (msg.find("Path:turn.end") != std::string::npos) {
                ctx->turn_end = true;
                ctx->done = true;
            } else if (msg.find("Path:response") != std::string::npos) {
                // Check for error responses
                if (msg.find("error") != std::string::npos || msg.find("403") != std::string::npos || msg.find("401") != std::string::npos) {
                    ESP_LOGE(kTag, "TTS service error: %s", msg.c_str());
                }
            }
            return;
        }
        if (ev->op_code != WS_TRANSPORT_OPCODES_BINARY) {
            return;
        }
        ESP_LOGD(kTag, "ws binary: offset=%d len=%d", ev->payload_offset, ev->data_len);
        if (ev->payload_offset > 0) {
            if (ctx->audio.size() + ev->data_len <= kMaxOggBytes) {
                ctx->audio.append(ev->data_ptr, ev->data_len);
            }
            return;
        }
        // 第一个分片带 header："...Path:audio\r\n"
        const char* p = ev->data_ptr;
        int len = ev->data_len;
        static const char* kPath = "Path:audio\r\n";
        const int kPathLen = 12;
        for (int i = 0; i + kPathLen <= len; ++i) {
            if (p[i] != 'P' || memcmp(p + i, kPath, kPathLen) != 0) {
                continue;
            }
            int off = i + kPathLen;
            if (off + 1 < len && p[off] == '\r' && p[off + 1] == '\n') off += 2;
            if (off < len && ctx->audio.size() + (len - off) <= kMaxOggBytes) {
                ctx->audio.append(p + off, len - off);
                ESP_LOGD(kTag, "audio data appended: %d bytes", len - off);
            }
            return;
        }
        ESP_LOGW(kTag, "binary frame without audio path, len=%d", len);
        return;
    }
    if (event == WEBSOCKET_EVENT_ERROR || event == WEBSOCKET_EVENT_CLOSED) {
        ctx->done = true;
    }
}

}  // namespace

namespace web3 {

// 内部单次合成（无重试）
// 内部单次合成（无重试）
// 内部单次合成（无重试）
static bool SynthesizeOnce(const std::string& text, const std::string& voice, int speed,
                           std::string& audio_out, std::string& err) {
    audio_out.clear();
    err.clear();
    if (text.empty()) {
        err = "文本为空";
        return false;
    }

    // Sec-MS-GEC token 依赖真实时间；等 SNTP 同步（最多 10s）
    for (int i = 0; i < 100 && time(nullptr) < 1700000000L; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (time(nullptr) < 1700000000L) {
        err = "系统时间未同步，跳过 TTS";
        return false;
    }

    char token[128] = {0};
    edge_token_v2(static_cast<uint64_t>(time(nullptr)), token, sizeof(token));

    char url[640];
    snprintf(url, sizeof(url),
             "wss://speech.platform.bing.com/consumer/speech/synthesize/readaloud/edge/v1"
             "?TrustedClientToken=6A5AA1D4EAFF4E9FB37E23D68491D6F4"
             "&ConnectionId=%s&Sec-MS-GEC=%s&Sec-MS-GEC-Version=2-143.0.3650.75",
             MakeUuid4Hex().c_str(), token);

    // 复用 WebSocket 连接避免频繁 TLS 握手
    static esp_websocket_client_handle_t g_ws_client = nullptr;
    static std::string g_ws_url;
    std::string url_str(url);

    if (g_ws_client != nullptr && g_ws_url != url_str) {
        esp_websocket_client_close(g_ws_client, pdMS_TO_TICKS(1000));
        esp_websocket_client_destroy(g_ws_client);
        g_ws_client = nullptr;
    }

    if (g_ws_client == nullptr) {
        esp_websocket_client_config_t cfg = {};
        cfg.uri = url_str.c_str();
        cfg.disable_auto_reconnect = false;  // 启用自动重连
        cfg.buffer_size = 4096;
        cfg.network_timeout_ms = 8000;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.task_stack = 6144;
        cfg.user_agent =
            "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
            "(KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36 Edg/143.0.0.0";
        g_ws_client = esp_websocket_client_init(&cfg);
        if (g_ws_client == nullptr) {
            err = "init websocket failed";
            return false;
        }
        g_ws_url = url_str;
        esp_websocket_client_append_header(g_ws_client, "Origin",
                                           "chrome-extension://jdiccldimpdaibmpdkjnbmckianbfold");
        esp_websocket_client_append_header(g_ws_client, "Pragma", "no-cache");
        esp_websocket_client_append_header(g_ws_client, "Cache-Control", "no-cache");
        esp_websocket_client_append_header(g_ws_client, "Accept-Encoding", "gzip, deflate, br, zstd");
        esp_websocket_client_append_header(g_ws_client, "Accept-Language", "en-US,en;q=0.9");
        std::string cookie = "muid=" + MakeUuid4HexUpper() + ";";
        esp_websocket_client_append_header(g_ws_client, "Cookie", cookie.c_str());
    } else {
        // 复用时更新 URL
        esp_websocket_client_set_uri(g_ws_client, url_str.c_str());
    }

    // 确保 SNI 正确（speech.platform.bing.com）
    // ESP-IDF websocket client 通过 uri 自动设置 SNI，确保 uri 包含正确的 host
    // 已在 cfg.uri 中包含正确的 host: speech.platform.bing.com

    Ctx ctx;
    esp_websocket_client_handle_t client = g_ws_client;
    esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, EventHandler, &ctx);

    if (esp_websocket_client_start(client) != ESP_OK) {
        esp_websocket_client_destroy(client);
        g_ws_client = nullptr;  // start 失败必须重置，否则下次复用坏 client
        err = "websocket start failed";
        return false;
    }

    int waited = 0;
    while (!ctx.connected && !ctx.done && waited < kConnectTimeoutMs) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    if (!ctx.connected) {
        esp_websocket_client_close(client, pdMS_TO_TICKS(1000));
        esp_websocket_client_destroy(client);
        g_ws_client = nullptr;  // 连接失败，下次重建
        err = "websocket connect timeout";
        return false;
    }

    std::string ts = JsDateString();
    // 请求 OGG/Opus，直接匹配现有 PlaySound 解码器
    std::string cfg_msg =
        "X-Timestamp:" + ts +
        "\r\nContent-Type:application/json; charset=utf-8\r\nPath:speech.config\r\n\r\n"
        "{\"context\":{\"synthesis\":{\"audio\":{\"metadataoptions\":"
        "{\"sentenceBoundaryEnabled\":\"false\",\"wordBoundaryEnabled\":\"false\"},"
        "\"outputFormat\":\"audio-24khz-48kbitrate-mono-mp3\"}}}}\r\n";
    esp_websocket_client_send_text(client, cfg_msg.c_str(), cfg_msg.size(), pdMS_TO_TICKS(5000));

    std::string msg = "X-RequestId:" + MakeUuid4Hex() +
                      "\r\nContent-Type:application/ssml+xml\r\nX-Timestamp:" + ts +
                      "Z\r\nPath:ssml\r\n\r\n" +
                      MakeSsml(text, voice, speed);
    esp_websocket_client_send_text(client, msg.c_str(), msg.size(), pdMS_TO_TICKS(5000));

    waited = 0;
    size_t last_size = 0;
    int quiet = 0;
    while (waited < kReadTimeoutMs && !ctx.done) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
        if (ctx.audio.size() > last_size) {
            last_size = ctx.audio.size();
            quiet = 0;
        } else if (ctx.audio.size() > 0) {
            quiet += 100;
            if (quiet >= 5000) {
                break;
            }
        }
    }

    // 复用连接：不销毁 client，仅关闭当前流
    esp_websocket_client_close(g_ws_client, pdMS_TO_TICKS(1000));
    // 不调用 destroy，保留连接供下次复用

    if (ctx.audio.empty()) {
        // 无音频：连接可能异常，销毁让下次重试重建
        esp_websocket_client_destroy(g_ws_client);
        g_ws_client = nullptr;
        err = "no audio";
        return false;
    }
    audio_out.swap(ctx.audio);
    ESP_LOGI(kTag, "tts ok %u bytes", (unsigned)audio_out.size());
    return true;
}
bool TtsSynthesizeOgg(const std::string& text, const std::string& voice, int speed,
                      std::string& audio_out, std::string& err) {
    if (text.empty()) { err = "文本为空"; return false; }

    // 等 SNTP 同步（最多 10s）
    for (int i = 0; i < 100 && time(nullptr) < 1700000000L; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (time(nullptr) < 1700000000L) {
        err = "系统时间未同步，跳过 TTS";
        return false;
    }

    // 多次重试 + 指数退避 + 随机抖动，应对临时性 WebSocket/TLS 失败
    // 1s, 2s, 4s, 8s, 12s, 12s（总约 39s，避免无限阻塞播报队列）
    const int kMaxRetries = 6;
    const int kRetryDelays[kMaxRetries] = {1000, 2000, 4000, 8000, 12000, 12000};

    for (int attempt = 0; attempt < kMaxRetries; ++attempt) {
        audio_out.clear();
        err.clear();
        if (SynthesizeOnce(text, voice, speed, audio_out, err)) {
            if (attempt > 0) {
                ESP_LOGI(kTag, "tts succeeded on attempt %d", attempt + 1);
            }
            return true;
        }
        ESP_LOGW(kTag, "tts attempt %d/%d failed: %s", attempt + 1, kMaxRetries, err.c_str());
        if (attempt + 1 < kMaxRetries) {
            // 加入 ±20% 随机抖动，避免多设备同时重试撞车
            int jitter = static_cast<int>(esp_random() % (kRetryDelays[attempt] / 5));
            vTaskDelay(pdMS_TO_TICKS(kRetryDelays[attempt] + jitter));
        }
    }
    ESP_LOGE(kTag, "tts failed after %d attempts, skip this item", kMaxRetries);
    return false;
}

bool SynthesizeNewsSpeech(const std::string& text, const std::string& voice, int speed,
                      std::string& ogg, std::string& err) {
    return TtsSynthesizeOgg(text, voice, speed, ogg, err);
}

}  // namespace web3
