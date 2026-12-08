#include "web3_speaker.h"

#include "application.h"
#include "web3.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <mutex>
#include <string>

namespace {

constexpr const char* kTag = "web3_speaker";

std::mutex g_mutex;
std::string g_pending_text;
SemaphoreHandle_t g_sem = nullptr;
TaskHandle_t g_task = nullptr;
bool g_playing = false;

void SpeakerTask(void*) {
    for (;;) {
        xSemaphoreTake(g_sem, portMAX_DELAY);

        std::string text;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            text.swap(g_pending_text);
        }
        if (text.empty()) {
            continue;
        }

        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle) {
            ESP_LOGI(kTag, "skip news speech: device busy");
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_playing) {
                continue;
            }
            g_playing = true;
        }

        std::string audio;
        std::string err;
        ESP_LOGI(kTag, "synthesizing news speech (%u chars)", (unsigned)text.size());
        web3::NewsBroadcastConfig cfg = web3::GetNewsBroadcastConfig();
        if (web3::SynthesizeNewsSpeech(text, cfg.voice, cfg.speed, audio, err)) {
            // 再次确认空闲，避免合成期间用户开始对话
            if (app.GetDeviceState() == kDeviceStateIdle) {
                app.GetAudioService().PlaySound(std::string_view(audio.data(), audio.size()));
            } else {
                ESP_LOGI(kTag, "drop news speech: device became busy");
            }
        } else {
            ESP_LOGW(kTag, "tts failed: %s", err.c_str());
        }

        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_playing = false;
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
            // 只保留最新一条待播报，避免积压
            g_pending_text = text;
        }
        if (g_sem != nullptr) {
            xSemaphoreGive(g_sem);
        }
    });
}
