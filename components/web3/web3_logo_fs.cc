#include "web3_logo.h"

#include "web3_internal.h"
#include "fs_icons.h"

#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_crt_bundle.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <sys/stat.h>

namespace {

constexpr const char* kTag = "web3_logo";
constexpr int kSize = 64;

const char* const kSymbols[] = {"BTC", "ETH", "BNB", "SOL", "USDT", "USDC"};
constexpr int kNumSymbols = 6;
const char* const kIconBase = "https://cdn.jsdelivr.net/npm/cryptocurrency-icons@0.18.1/32/color/";

static std::mutex g_mutex;
static bool g_mounted = false;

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

bool DownloadToFile(int idx, const std::string& local_path) {
    std::string url = std::string(kIconBase) + Lower(kSymbols[idx]) + ".png";
    web3::AllowHost(url);
    ESP_LOGI(kTag, "Downloading %s from %s", kSymbols[idx], url.c_str());

    esp_http_client_config_t config = {
        .url = url.c_str(),
        .method = HTTP_METHOD_GET,
        .timeout_ms = 20000,
        .buffer_size = 8192,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(kTag, "esp_http_client_init failed for %s", kSymbols[idx]);
        return false;
    }

    FILE* f = fopen(local_path.c_str(), "wb");
    if (!f) {
        ESP_LOGE(kTag, "fopen failed for %s", local_path.c_str());
        esp_http_client_cleanup(client);
        return false;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_http_client_open failed for %s: %s", kSymbols[idx], esp_err_to_name(err));
        fclose(f);
        unlink(local_path.c_str());
        esp_http_client_cleanup(client);
        return false;
    }

    int64_t content_length = esp_http_client_fetch_headers(client);
    int status_code = esp_http_client_get_status_code(client);
    ESP_LOGI(kTag, "%s HTTP status: %d, content_length: %lld", kSymbols[idx], status_code, content_length);
    
    if (status_code != 200 || content_length <= 0 || content_length > 50 * 1024) {
        ESP_LOGE(kTag, "%s invalid response: status=%d, len=%lld", kSymbols[idx], status_code, content_length);
        fclose(f);
        unlink(local_path.c_str());
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    std::vector<char> buffer(4096);
    int total_read = 0;
    while (true) {
        int read = esp_http_client_read(client, buffer.data(), buffer.size());
        if (read <= 0) break;
        fwrite(buffer.data(), 1, read, f);
        total_read += read;
        if (total_read > 50 * 1024) break;
    }

    fclose(f);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (total_read > 100) {
        ESP_LOGI(kTag, "%s downloaded %d bytes to %s", kSymbols[idx], total_read, local_path.c_str());
        return true;
    }

    ESP_LOGE(kTag, "%s download too small: %d bytes", kSymbols[idx], total_read);
    unlink(local_path.c_str());
    return false;
}

void FetchTask(void*) {
    vTaskDelay(pdMS_TO_TICKS(30000));

    if (!g_mounted) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_mounted) {
            g_mounted = fs_icons::Mount();
        }
    }

    if (!g_mounted) {
        ESP_LOGE(kTag, "LittleFS not mounted, aborting icon fetch");
        vTaskDelete(nullptr);
        return;
    }

    for (int i = 0; i < kNumSymbols; i++) {
        std::string sym = Lower(kSymbols[i]);
        std::string local_path = "/icons/icon/" + sym + ".png";

        struct stat st;
        if (stat(local_path.c_str(), &st) == 0 && st.st_size > 100) {
            ESP_LOGI(kTag, "%s already cached", kSymbols[i]);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        bool ok = DownloadToFile(i, local_path);
        if (!ok) {
            ESP_LOGW(kTag, "%s download failed, retrying in 15s", kSymbols[i]);
            vTaskDelay(pdMS_TO_TICKS(15000));
            ok = DownloadToFile(i, local_path);
        }
        if (!ok) {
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
    if (!g_mounted) {
        g_mounted = fs_icons::Mount();
    }
    if (!g_mounted) return nullptr;

    std::string path = fs_icons::GetPath(symbol);
    // Return dummy descriptor with path in data field
    // The caller should use lv_image_set_src(img, path.c_str()) via GetIconPath()
    static thread_local lv_img_dsc_t dummy;
    dummy.header.magic = LV_IMAGE_HEADER_MAGIC;
    dummy.header.cf = LV_COLOR_FORMAT_RAW;  // marker
    dummy.data = reinterpret_cast<const uint8_t*>(path.c_str());
    return &dummy;
}

const char* GetIconPath(const char* symbol) {
    if (symbol == nullptr) return nullptr;
    int idx = IndexOf(Upper(symbol));
    if (idx < 0) return nullptr;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_mounted) {
        g_mounted = fs_icons::Mount();
    }
    if (!g_mounted) return nullptr;

    // 文件还没下载完时返回 nullptr，让屏幕先显示字母徽标
    if (!fs_icons::Exists(symbol)) return nullptr;

    static thread_local std::string cached_path;
    cached_path = fs_icons::GetPath(symbol);
    return cached_path.c_str();
}

void Prefetch() {
    static bool started = false;
    if (started) return;
    started = true;
    xTaskCreate(FetchTask, "web3_logo_fs", 8192, nullptr, 2, nullptr);
}

}  // namespace web3_logo
