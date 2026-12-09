#include "web3_speaker.h"

#include "application.h"
#include "web3.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <deque>
#include <mutex>
#include <string>

namespace {

constexpr const char* kTag = "web3_speaker";
constexpr size_t kMaxQueue = 32;  // 待播报队列上限，超出丢弃最旧的

std::mutex g_mutex;
std::deque<std::string> g_queue;
SemaphoreHandle_t g_sem = nullptr;
TaskHandle_t g_task = nullptr;

bool TakeNext(std::string& text) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_queue.empty()) {
        return false;
    }
    text = std::move(g_queue.front());
    g_queue.pop_front();
    return true;
}

void RequeueFront(std::string&& text) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_queue.push_front(std::move(text));
}

// 等待音频播放彻底结束（最长 max_sec 秒）
bool WaitPlaybackIdle(int max_sec) {
    auto& audio = Application::GetInstance().GetAudioService();
    for (int i = 0; i < max_sec * 10; i++) {
        if (audio.IsPlaybackIdle()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return audio.IsPlaybackIdle();
}

void SpeakerTask(void*) {
    for (;;) {
        xSemaphoreTake(g_sem, portMAX_DELAY);

        std::string text;
        if (!TakeNext(text)) {
            continue;
        }

        auto& app = Application::GetInstance();
        // 设备忙：放回队列，稍后重试（不丢新闻）
        if (app.GetDeviceState() != kDeviceStateIdle) {
            ESP_LOGI(kTag, "device busy, requeue speech");
            RequeueFront(std::move(text));
            vTaskDelay(pdMS_TO_TICKS(5000));
            xSemaphoreGive(g_sem);
            continue;
        }

        std::string audio;
        std::string err;
        ESP_LOGI(kTag, "synthesizing news speech (%u chars)", (unsigned)text.size());
        web3::NewsBroadcastConfig cfg = web3::GetNewsBroadcastConfig();
        bool ok = false;
        for (int attempt = 0; attempt < 2 && !ok; attempt++) {
            if (web3::SynthesizeNewsSpeech(text, cfg.voice, cfg.speed, audio, err)) {
                ok = true;
            } else {
                ESP_LOGW(kTag, "tts attempt %d failed: %s", attempt + 1, err.c_str());
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }

        if (!ok || audio.empty()) {
            ESP_LOGW(kTag, "tts failed, drop speech");
            continue;
        }

        // 合成期间用户可能开始对话：忙则放回队列
        if (app.GetDeviceState() != kDeviceStateIdle) {
            ESP_LOGI(kTag, "device became busy, requeue speech");
            RequeueFront(std::move(text));
            vTaskDelay(pdMS_TO_TICKS(5000));
            xSemaphoreGive(g_sem);
            continue;
        }

        app.GetAudioService().PlaySound(std::string_view(audio.data(), audio.size()));
        // 等播放真正结束后再播下一条，避免重叠
        if (!WaitPlaybackIdle(60)) {
            ESP_LOGW(kTag, "playback timeout");
        }
    }
}

}  // namespace

void StartWeb3NewsSpeaker() {
    if (g_task != nullptr) {
        return;
    }
    g_sem = xSemaphoreCreateBinary();
    xTaskCreate(SpeakerTask, "web3_tts", 12288, nullptr, 3, &g_task);

    web3::SetNewsSpeaker([](const std::string& text) {
        if (text.empty()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_queue.size() >= kMaxQueue) {
                ESP_LOGW(kTag, "speech queue full, drop oldest");
                g_queue.pop_front();
            }
            g_queue.push_back(text);
        }
        if (g_sem != nullptr) {
            xSemaphoreGive(g_sem);
        }
    });
}
