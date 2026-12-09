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
constexpr const char* kNvsPrefix = "logo_";
constexpr int kSize = 32;

const char* const kSymbols[] = {"BTC", "ETH", "BNB", "SOL", "USDT", "USDC"};
constexpr int kNumSymbols = 6;
const char* const kIconBase = "https://cdn.jsdelivr.net/npm/cryptocurrency-icons@0.18.1/32/color/";

static uint8_t g_pixels[kNumSymbols][kSize * kSize * 4];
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

bool LoadFromNvs(int idx, std::vector<uint8_t>& px, lv_img_dsc_t& dsc) {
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
    if (err != ESP_OK) return false;
    dsc = {};
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_ARGB8888_PREMULTIPLIED;
    dsc.header.w = kSize; dsc.header.h = kSize; dsc.header.stride = kSize * 4;
    dsc.data = px.data(); dsc.data_size = px.size();
    dsc.header.flags = LV_IMAGE_FLAGS_PREMULTIPLIED;
    return true;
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

bool DownloadIcon(int idx, std::vector<uint8_t>& px, lv_img_dsc_t& dsc) {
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
    if (w == kSize && h == kSize) {
        for (int y = 0; y < kSize; y++) {
            for (int x = 0; x < kSize; x++) {
                const unsigned char* p = decoded + (y * w + x) * 4;
                // Premultiply alpha
                uint8_t a = p[3];
                uint8_t r = (p[0] * a) / 255;
                uint8_t g = (p[1] * a) / 255;
                uint8_t b = (p[2] * a) / 255;
                size_t off = (static_cast<size_t>(y) * kSize + x) * 4;
                // ARGB8888: little-endian = B, G, R, A in memory
                px[off] = b;
                px[off + 1] = g;
                px[off + 2] = r;
                px[off + 3] = a;
            }
        }
    } else {
        for (int y = 0; y < kSize; y++) {
            for (int x = 0; x < kSize; x++) {
                int sx = x * w / kSize;
                int sy = y * h / kSize;
                const unsigned char* p = decoded + (sy * w + sx) * 4;
                uint8_t a = p[3];
                uint8_t r = (p[0] * a) / 255;
                uint8_t g = (p[1] * a) / 255;
                uint8_t b = (p[2] * a) / 255;
                size_t off = (static_cast<size_t>(y) * kSize + x) * 4;
                px[off] = b;
                px[off + 1] = g;
                px[off + 2] = r;
                px[off + 3] = a;
            }
        }
    }
    free(decoded);
    dsc = {};
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_ARGB8888_PREMULTIPLIED;
    dsc.header.w = kSize; dsc.header.h = kSize; dsc.header.stride = kSize * 4;
    dsc.data = px.data(); dsc.data_size = px.size();
    dsc.header.flags = LV_IMAGE_FLAGS_PREMULTIPLIED;
    return true;
}

void PutIcon(int idx, const std::vector<uint8_t>& px, lv_img_dsc_t& dsc) {
    if (idx < 0 || px.size() != sizeof(g_pixels[idx])) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    memcpy(g_pixels[idx], px.data(), px.size());
    g_icons[idx] = dsc;
    g_icons[idx].data = g_pixels[idx];
    g_icons[idx].header.flags = LV_IMAGE_FLAGS_PREMULTIPLIED;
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
        lv_img_dsc_t dsc;
        if (LoadFromNvs(i, px, dsc)) {
            PutIcon(i, px, dsc);
            ESP_LOGI(kTag, "%s loaded from NVS", kSymbols[i]);
        } else if (DownloadIcon(i, px, dsc)) {
            SaveToNvs(i, px);
            PutIcon(i, px, dsc);
            ESP_LOGI(kTag, "%s downloaded and cached", kSymbols[i]);
        } else {
            ESP_LOGW(kTag, "%s failed (use letter badge)", kSymbols[i]);
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    vTaskDelete(nullptr);
}

}  // namespace

namespace web3_logo {

const lv_img_dsc_t* GetIcon(const char* symbol) {
    if (symbol == nullptr) return nullptr;
    int idx = IndexOf(Upper(symbol));
    if (idx < 0) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_ready[idx]) return nullptr;
    return &g_icons[idx];
}

void Prefetch() {
    static bool started = false;
    if (started) return;
    started = true;
    xTaskCreate(FetchTask, "web3_logo", 8192, nullptr, 2, nullptr);
}

}  // namespace web3_logo