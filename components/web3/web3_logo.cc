#include "web3_logo.h"

#include "web3_internal.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#define LODEPNG_NO_COMPILE_CPP
extern "C" {
#include "lodepng.h"
}

namespace {

constexpr const char* kTag = "web3_logo";
constexpr const char* kNvsNs = "web3";
// v2: 缓存为原始 RGBA；旧版本存过 RGB565/预乘 ARGB，前缀变化让旧缓存全部失效
constexpr const char* kNvsPrefix = "logo2_";
constexpr int kSize = 32;

const char* const kSymbols[] = {"BTC", "ETH", "BNB", "SOL", "USDT", "USDC"};
constexpr int kNumSymbols = 6;
const char* const kIconBase = "https://cdn.jsdelivr.net/npm/cryptocurrency-icons@0.18.1/32/color/";

static uint8_t g_pixels[kNumSymbols][kSize * kSize * 4];  // 原始 RGBA
static uint16_t g_rgb565[kNumSymbols][kSize * kSize];     // 合成到底色后的不透明 RGB565
static lv_img_dsc_t g_icons[kNumSymbols];
static bool g_ready[kNumSymbols] = {};
static std::mutex g_mutex;

std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string Upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    return s;
}
int IndexOf(const std::string& sym) {
    for (int i = 0; i < kNumSymbols; i++) {
        if (Upper(kSymbols[i]) == sym) return i;
    }
    return -1;
}
std::string NvsKey(const std::string& sym) { return std::string(kNvsPrefix) + Lower(sym); }

bool LoadFromNvs(int idx, std::vector<uint8_t>& px) {
    std::string key = NvsKey(kSymbols[idx]);
    nvs_handle_t h;
    if (nvs_open(kNvsNs, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = 0;
    esp_err_t err = nvs_get_blob(h, key.c_str(), nullptr, &len);
    if (err != ESP_OK || len != static_cast<size_t>(kSize * kSize * 4)) {
        nvs_close(h); return false;
    }
    px.resize(len);
    err = nvs_get_blob(h, key.c_str(), px.data(), &len);
    nvs_close(h);
    return err == ESP_OK;
}

void SaveToNvs(int idx, const std::vector<uint8_t>& px) {
    std::string key = NvsKey(kSymbols[idx]);
    nvs_handle_t h;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t err = nvs_set_blob(h, key.c_str(), px.data(), px.size());
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) ESP_LOGW(kTag, "save %s failed: %s", kSymbols[idx], esp_err_to_name(err));
}

bool DownloadIcon(int idx, std::vector<uint8_t>& px) {
    std::string url = std::string(kIconBase) + Lower(kSymbols[idx]) + ".png";
    web3::AllowHost(url);
    std::string png;
    if (!web3::HttpGet(url, png) || png.empty()) return false;

    unsigned char* decoded = nullptr;
    unsigned w = 0, h = 0;
    unsigned err = lodepng_decode32(&decoded, &w, &h,
                                    reinterpret_cast<const unsigned char*>(png.data()), png.size());
    if (err != 0 || decoded == nullptr || w == 0 || h == 0 || w > 64 || h > 64) {
        if (decoded) free(decoded);
        return false;
    }
    px.resize(kSize * kSize * 4);
    for (int y = 0; y < kSize; y++) {
        for (int x = 0; x < kSize; x++) {
            int sx = x * w / kSize;
            int sy = y * h / kSize;
            const unsigned char* p = decoded + (sy * w + sx) * 4;
            size_t off = (static_cast<size_t>(y) * kSize + x) * 4;
            px[off] = p[0];
            px[off + 1] = p[1];
            px[off + 2] = p[2];
            px[off + 3] = p[3];
        }
    }
    free(decoded);
    return true;
}

void PutIcon(int idx, const std::vector<uint8_t>& px) {
    if (idx < 0 || px.size() != sizeof(g_pixels[idx])) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    memcpy(g_pixels[idx], px.data(), px.size());
    g_ready[idx] = true;
}

void FetchTask(void*) {
    vTaskDelay(pdMS_TO_TICKS(30000));
    for (int i = 0; i < kNumSymbols; i++) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_ready[i]) continue;
        }
        std::vector<uint8_t> px;
        if (LoadFromNvs(i, px)) {
            PutIcon(i, px);
            ESP_LOGI(kTag, "%s loaded from NVS", kSymbols[i]);
        } else {
            bool ok = DownloadIcon(i, px);
            if (!ok) {
                // 开机阶段 TLS 偶发超时，稍后重试一次
                vTaskDelay(pdMS_TO_TICKS(15000));
                ok = DownloadIcon(i, px);
            }
            if (ok) {
                SaveToNvs(i, px);
                PutIcon(i, px);
                ESP_LOGI(kTag, "%s downloaded and cached", kSymbols[i]);
            } else {
                ESP_LOGW(kTag, "%s failed (use letter badge)", kSymbols[i]);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    vTaskDelete(nullptr);
}

}  // namespace

namespace web3_logo {

const lv_img_dsc_t* GetIcon(const char* symbol, uint32_t bg_color) {
    if (symbol == nullptr) return nullptr;
    int idx = IndexOf(Upper(symbol));
    if (idx < 0) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_ready[idx]) return nullptr;

    // 把 RGBA 图标合成到容器底色上，输出不透明 RGB565：
    // 不依赖 LVGL 的 alpha 混合路径，任何显示格式下都稳定
    const uint8_t* src = g_pixels[idx];
    uint8_t br = (bg_color >> 16) & 0xff;
    uint8_t bg = (bg_color >> 8) & 0xff;
    uint8_t bb = bg_color & 0xff;
    for (int i = 0; i < kSize * kSize; i++) {
        uint32_t a = src[i * 4 + 3];
        uint8_t r = (src[i * 4] * a + br * (255 - a)) / 255;
        uint8_t g = (src[i * 4 + 1] * a + bg * (255 - a)) / 255;
        uint8_t b = (src[i * 4 + 2] * a + bb * (255 - a)) / 255;
        g_rgb565[idx][i] = lv_color_to_u16(lv_color_make(r, g, b));
    }

    lv_img_dsc_t& dsc = g_icons[idx];
    dsc = {};
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc.header.w = kSize;
    dsc.header.h = kSize;
    dsc.header.stride = kSize * 2;
    dsc.data = reinterpret_cast<const uint8_t*>(g_rgb565[idx]);
    dsc.data_size = sizeof(g_rgb565[idx]);
    return &dsc;
}

void Prefetch() {
    static bool started = false;
    if (started) return;
    started = true;
    xTaskCreate(FetchTask, "web3_logo", 8192, nullptr, 2, nullptr);
}

}  // namespace web3_logo
