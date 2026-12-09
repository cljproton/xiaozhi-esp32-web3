#include "fs_icons.h"

#include <esp_err.h>
#include <esp_log.h>
#include <esp_littlefs.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstring>

#define TAG "fs_icons"

namespace fs_icons {

namespace {

// LittleFS 区分大小写，文件名统一用小写符号（如 eth.png）
std::string Lower(const char* symbol) {
    std::string s = symbol ? symbol : "";
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string FilePath(const char* symbol) { return "/icons/icon/" + Lower(symbol) + ".png"; }

}  // namespace

bool Mount() {
    esp_vfs_littlefs_conf_t conf = {
        .base_path = "/icons",
        .partition_label = "icons",
        .format_if_mount_failed = true,
        .dont_mount = false,
    };

    esp_err_t ret = esp_vfs_littlefs_register(&conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount LittleFS icons partition: %s", esp_err_to_name(ret));
        return false;
    }

    size_t total = 0, used = 0;
    ret = esp_littlefs_info(conf.partition_label, &total, &used);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get LittleFS info: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "LittleFS icons partition: total=%d KB, used=%d KB", total / 1024, used / 1024);
    }

    // Create icon directory if not exists
    struct stat st;
    if (stat("/icons/icon", &st) != 0) {
        if (mkdir("/icons/icon", 0755) != 0) {
            ESP_LOGW(TAG, "Failed to create /icons/icon dir: %s", strerror(errno));
        }
    }

    return true;
}

bool Exists(const char* symbol) {
    struct stat st;
    return stat(FilePath(symbol).c_str(), &st) == 0 && st.st_size > 0;
}

std::string GetPath(const char* symbol) { return "L:/icon/" + Lower(symbol) + ".png"; }

bool Remove(const char* symbol) { return unlink(FilePath(symbol).c_str()) == 0; }

}  // namespace fs_icons
