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
#include <set>
#include <string>
#include <time.h>
#include <vector>
#include <sys/stat.h>

namespace {

constexpr const char* kTag = "web3_logo";
constexpr int kSize = 64;

const char* const kSymbols[] = {"BTC", "ETH", "BNB", "SOL", "USDT", "USDC"};
constexpr int kNumSymbols = 6;
const char* const kIconBase = "https://cdn.jsdelivr.net/npm/cryptocurrency-icons@0.18.1/32/color/";

// 公开图标库没有的代币：固件内置
extern const uint8_t steth_png_start[] asm("_binary_steth_png_start");
extern const uint8_t steth_png_end[] asm("_binary_steth_png_end");
extern const uint8_t wsteth_png_start[] asm("_binary_wsteth_png_start");
extern const uint8_t wsteth_png_end[] asm("_binary_wsteth_png_end");

struct EmbeddedIcon {
    const char* key;
    const uint8_t* start;
    const uint8_t* end;
};
const EmbeddedIcon kEmbedded[] = {
    {"steth", steth_png_start, steth_png_end},
    {"wsteth", wsteth_png_start, wsteth_png_end},
};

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

bool DownloadUrl(const std::string& url, const std::string& local_path) {
    web3::AllowHost(url);
    ESP_LOGI(kTag, "Downloading %s", url.c_str());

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
        ESP_LOGE(kTag, "esp_http_client_init failed for %s", url.c_str());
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
        ESP_LOGE(kTag, "esp_http_client_open failed: %s", esp_err_to_name(err));
        fclose(f);
        unlink(local_path.c_str());
        esp_http_client_cleanup(client);
        return false;
    }

    int64_t content_length = esp_http_client_fetch_headers(client);
    int status_code = esp_http_client_get_status_code(client);
    ESP_LOGI(kTag, "HTTP status: %d, content_length: %lld", status_code, (long long)content_length);

    if (status_code != 200 || content_length <= 0 || content_length > 50 * 1024) {
        ESP_LOGE(kTag, "invalid response: status=%d, len=%lld", status_code, (long long)content_length);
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
        ESP_LOGI(kTag, "downloaded %d bytes to %s", total_read, local_path.c_str());
        return true;
    }

    ESP_LOGE(kTag, "download too small: %d bytes", total_read);
    unlink(local_path.c_str());
    return false;
}

bool DownloadToFile(int idx, const std::string& local_path) {
    return DownloadUrl(std::string(kIconBase) + Lower(kSymbols[idx]) + ".png", local_path);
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

// 内置图标写入 LittleFS（首次使用时）
bool WriteEmbeddedIcon(const std::string& key) {
    for (const auto& e : kEmbedded) {
        if (key != e.key) continue;
        std::string path = "/icons/icon/" + key + ".png";
        FILE* f = fopen(path.c_str(), "wb");
        if (f == nullptr) return false;
        size_t len = static_cast<size_t>(e.end - e.start);
        size_t n = fwrite(e.start, 1, len, f);
        fclose(f);
        return n == len;
    }
    return false;
}

// 自定义代币：按 symbol 从 jsdelivr 的 cryptocurrency-icons 取图（全球可达）
void FetchCustomIconTask(void* arg) {
    std::string sym = *static_cast<std::string*>(arg);
    delete static_cast<std::string*>(arg);

    if (!g_mounted) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_mounted) g_mounted = fs_icons::Mount();
    }

    std::string local_path = "/icons/icon/" + sym + ".png";
    if (!DownloadUrl(std::string(kIconBase) + sym + ".png", local_path)) {
        ESP_LOGW(kTag, "custom icon not found: %s", sym.c_str());
    }
    vTaskDelete(nullptr);
}

bool IconKeyIsBuiltin(const std::string& key) {
    for (const auto& e : kEmbedded) {
        if (key == e.key) return true;
    }
    return false;
}

// 图标键：内置币种原样，自定义代币取 symbol 的最后一个词（如 "TOEN STETH" -> "steth"）
std::string IconKey(const char* symbol) {
    if (symbol == nullptr) return "";
    std::string s = symbol;
    size_t sp = s.find_last_of(' ');
    if (sp != std::string::npos && sp + 1 < s.size()) s = s.substr(sp + 1);
    return Lower(s);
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

namespace {

// 同一地址每个开机周期只尝试一次
std::set<std::string> g_tried;

void RequestCustomIcon(const std::string& key) {
    if (static_cast<uint32_t>(time(nullptr)) < 1700000000U) return;  // 网络/时间未就绪
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_tried.insert(key).second) return;
    }
    auto* arg = new std::string(key);
    if (xTaskCreate(FetchCustomIconTask, "web3_icon_1x", 8192, arg, 2, nullptr) != pdPASS) {
        delete arg;
    }
}

}  // namespace

const char* GetIconPath(const char* symbol, const char* coin_id) {
    (void)coin_id;
    std::string key = IconKey(symbol);
    if (key.empty()) return nullptr;

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_mounted) {
            g_mounted = fs_icons::Mount();
        }
    }
    if (!g_mounted) return nullptr;

    if (!fs_icons::Exists(key.c_str()) && IconKeyIsBuiltin(key)) {
        WriteEmbeddedIcon(key);
    }
    if (fs_icons::Exists(key.c_str())) {
        static thread_local std::string cached_path;
        cached_path = fs_icons::GetPath(key.c_str());
        return cached_path.c_str();
    }

    // 文件还没下载完时返回 nullptr，让屏幕先显示字母徽标；这里顺手补一次自定义图标
    RequestCustomIcon(key);
    return nullptr;
}

void Prefetch() {
    static bool started = false;
    if (started) return;
    started = true;
    xTaskCreate(FetchTask, "web3_logo_fs", 8192, nullptr, 2, nullptr);
}

}  // namespace web3_logo
