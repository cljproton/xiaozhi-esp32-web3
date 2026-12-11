#include "web3_speaker.h"

#include "application.h"
#include "web3.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <deque>
#include <utility>
#include <mutex>
#include <string>

namespace {

constexpr const char* kTag = "web3_speaker";
constexpr size_t kMaxQueue = 32;       // 播报队列上限
constexpr int64_t kSpeechTtlMs = 5 * 60 * 1000;  // 播报条目 TTL：5 分钟超时丢弃

// 高优先级=实时快讯（插队头），低优先级=定时汇总（追加尾）
struct SpeakItem {
    std::string text;
    bool high_priority = false;
    int64_t enqueue_ms = 0;
    int64_t publish_ms = 0;  // 新闻发布时间，用于 E2E 延迟
};

std::mutex g_mutex;
std::deque<SpeakItem> g_queue;
SemaphoreHandle_t g_sem = nullptr;
TaskHandle_t g_task = nullptr;

// 高优取头，低优取尾（高优总是先播）
bool TakeNext(SpeakItem& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    int64_t now = esp_timer_get_time() / 1000;
    int depth = (int)g_queue.size();
    // 先找高优先级项（从头部）
    for (auto it = g_queue.begin(); it != g_queue.end(); ++it) {
        if (it->high_priority) {
            ESP_LOGI(kTag, "[WEB3_METRIC] dequeue prio=%d wait_ms=%lld depth=%d",
                     1, (long long)(now - it->enqueue_ms), depth);
            out = std::move(*it);
            g_queue.erase(it);
            return true;
        }
    }
    // 无高优则取低优（从头部，FIFO）
    if (!g_queue.empty()) {
        ESP_LOGI(kTag, "[WEB3_METRIC] dequeue prio=%d wait_ms=%lld depth=%d",
                 0, (long long)(now - g_queue.front().enqueue_ms), depth);
        out = std::move(g_queue.front());
        g_queue.pop_front();
        return true;
    }
    return false;
}

void RequeueFront(SpeakItem&& item) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_queue.push_front(std::move(item));
}

// 清理所有超时条目，返回是否还有剩余
bool DropExpiredLocked() {
    int64_t now = esp_timer_get_time() / 1000;
    size_t before = g_queue.size();
    for (auto it = g_queue.begin(); it != g_queue.end();) {
        if (now - it->enqueue_ms > kSpeechTtlMs) {
            ESP_LOGW(kTag, "[WEB3_METRIC] drop reason=ttl prio=%d age_ms=%lld", it->high_priority ? 1 : 0, (long long)(now - it->enqueue_ms));
            it = g_queue.erase(it);
        } else {
            ++it;
        }
    }
    return g_queue.size() < before;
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

        SpeakItem item;
        // 出队前先清理超时项
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            DropExpiredLocked();
        }
        if (!TakeNext(item)) {
            continue;
        }

        auto& app = Application::GetInstance();
        // 设备忙：暂存并 TTL 检查，超时则丢弃（不无限重排）
        if (app.GetDeviceState() != kDeviceStateIdle) {
            int64_t now = esp_timer_get_time() / 1000;
            if (now - item.enqueue_ms > kSpeechTtlMs) {
                ESP_LOGW(kTag, "[WEB3_METRIC] drop reason=busy_expired prio=%d age_ms=%lld",
                         item.high_priority ? 1 : 0, (long long)(now - item.enqueue_ms));
                continue;
            }
            ESP_LOGI(kTag, "device busy, requeue speech");
            RequeueFront(std::move(item));
            vTaskDelay(pdMS_TO_TICKS(5000));
            xSemaphoreGive(g_sem);
            continue;
        }

        std::string audio;
        std::string err;
        ESP_LOGI(kTag, "synthesizing news speech (%u chars, %s)",
                 (unsigned)item.text.size(), item.high_priority ? "realtime" : "digest");
        web3::NewsBroadcastConfig cfg = web3::GetNewsBroadcastConfig();
        // SynthesizeNewsSpeech 内部已做 6 次重试（指数退避），此处不再嵌套重试
        int64_t tts_start = esp_timer_get_time() / 1000;
        bool ok = web3::SynthesizeNewsSpeech(item.text, cfg.voice, cfg.speed, audio, err);
        int64_t tts_dur = esp_timer_get_time() / 1000 - tts_start;
        if (ok && !audio.empty()) {
            ESP_LOGI(kTag, "[WEB3_METRIC] tts ok dur_ms=%lld bytes=%u",
                     (long long)tts_dur, (unsigned)audio.size());
        } else {
            ESP_LOGW(kTag, "[WEB3_METRIC] drop reason=tts_fail dur_ms=%lld", (long long)tts_dur);
            continue;
        }

        // 合成期间用户可能开始对话：忙则暂存（TTL 内）
        if (app.GetDeviceState() != kDeviceStateIdle) {
            int64_t now = esp_timer_get_time() / 1000;
            if (now - item.enqueue_ms > kSpeechTtlMs) {
                ESP_LOGW(kTag, "[WEB3_METRIC] drop reason=busy2_expired prio=%d age_ms=%lld",
                         item.high_priority ? 1 : 0, (long long)(now - item.enqueue_ms));
                continue;
            }
            ESP_LOGI(kTag, "device became busy, requeue speech");
            RequeueFront(std::move(item));
            vTaskDelay(pdMS_TO_TICKS(5000));
            xSemaphoreGive(g_sem);
            continue;
        }

        int64_t play_at = esp_timer_get_time() / 1000;
        int64_t e2e = (item.publish_ms > 0) ? (play_at - item.publish_ms) : -1;
        ESP_LOGI(kTag, "[WEB3_METRIC] play_start prio=%d text_len=%u e2e_ms=%lld age_ms=%lld",
                 item.high_priority ? 1 : 0, (unsigned)item.text.size(),
                 (long long)e2e, (long long)(play_at - item.enqueue_ms));
        app.GetAudioService().PlaySound(std::string_view(audio.data(), audio.size()));
        // 非抢占：当前条播完再播下一条（即使高优到达也不打断音频）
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

    web3::SetNewsSpeaker([](const std::string& text, bool high_priority, int64_t publish_ms) {
        if (text.empty()) {
            return;
        }
        SpeakItem item;
        item.text = text;
        item.high_priority = high_priority;
        item.publish_ms = publish_ms;
        item.enqueue_ms = esp_timer_get_time() / 1000;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_queue.size() >= kMaxQueue) {
                // 满时优先丢弃最旧的低优先级项
                auto it = std::find_if(g_queue.begin(), g_queue.end(),
                                       [](const SpeakItem& i) { return !i.high_priority; });
                if (it != g_queue.end()) g_queue.erase(it);
                else g_queue.pop_front();  // 全是高优则丢最旧
                ESP_LOGW(kTag, "speech queue full, dropped oldest");
            }
            // 高优插队头，低优追加尾
            if (high_priority) {
                g_queue.push_front(std::move(item));
            } else {
                g_queue.push_back(std::move(item));
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ESP_LOGI(kTag, "[WEB3_METRIC] enqueue prio=%d depth=%d text_len=%u e2e_ms=%lld",
                     high_priority ? 1 : 0, (int)g_queue.size(), (unsigned)text.size(),
                     (long long)(publish_ms > 0 ? (esp_timer_get_time() / 1000 - publish_ms) : -1));
        }
        if (g_sem != nullptr) {
            xSemaphoreGive(g_sem);
        }
    });
}
