#include "web3_internal.h"

#include <esp_log.h>
#include <esp_sntp.h>
#include <sys/time.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace {

constexpr const char* kTag = "web3_sync";
SemaphoreHandle_t g_wake = nullptr;

int64_t NowMs() {
    return esp_timer_get_time() / 1000;
}

void SpeakItems(const std::vector<web3::NewsItem>& items, bool digest) {
    if (items.empty()) {
        return;
    }
    if (digest) {
        // 定时汇总 = 低优先级，不插队，不影响实时快讯
        std::string text = "新闻汇总。";
        text += web3::BuildNewsDigest(items, SIZE_MAX);
        if (!text.empty()) {
            ESP_LOGI(kTag, "news speak digest (%u items, low priority)", (unsigned)items.size());
            web3::NotifyNewsText(text, false, items.empty() ? 0 : items.front().publish_ms);
        }
    } else {
        // 实时快讯 = 高优先级，插队到播报队列头部
        for (const auto& item : items) {
            std::string text = "快讯：" + item.source + "。" + item.text;
            ESP_LOGI(kTag, "news speak realtime: %s (high priority) pub_ms=%lld",
                     item.source.c_str(), (long long)item.publish_ms);
            web3::NotifyNewsText(text, true, item.publish_ms);
        }
    }
}

// 单任务串行：TLS 握手吃内存，并发会把设备 OOM
void SyncTask(void*) {
    // 等网络栈准备好，避免在 tcpip 初始化前做 DNS/HTTP 触发断言
    vTaskDelay(pdMS_TO_TICKS(10000));

    // 启动 SNTP：价格 24h 涨跌依赖真实时间
    sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_init();

    int64_t next_full = 0;
    int64_t next_news = 0;
    int64_t next_digest = 0;
    bool first = true;

    for (;;) {
        web3::NewsBroadcastConfig cfg = web3::GetNewsBroadcastConfig();
        int64_t now = NowMs();

        int news_interval_ms = (cfg.realtime_enabled || cfg.digest_enabled)
                                   ? cfg.poll_sec * 1000
                                   : 10 * 60 * 1000;
        if (news_interval_ms < 60000) {
            news_interval_ms = 60000;
        }
        int full_interval_ms = 10 * 60 * 1000;
        int digest_interval_ms = cfg.digest_min * 60 * 1000;
        if (digest_interval_ms < 5 * 60 * 1000) {
            digest_interval_ms = 5 * 60 * 1000;
        }

        bool do_news = first || now >= next_news;
        bool do_full = first || now >= next_full;
        if (cfg.digest_enabled && next_digest == 0) {
            next_digest = now + digest_interval_ms;
        }
        bool do_digest = cfg.digest_enabled && now >= next_digest;

        bool news_ok = true;
        bool btc_ok = true;
        bool evm_ok = true;
        bool price_ok = true;

        if (do_news) {
            news_ok = web3::RefreshNews();
            next_news = NowMs() + news_interval_ms;

            if (cfg.realtime_enabled) {
                auto pending = web3::ConsumePendingNews();
                if (!pending.empty()) {
                    SpeakItems(pending, false);
                }
            } else if (!cfg.digest_enabled) {
                // 两种播报都关：丢弃积压，只保留缓存供查询
                web3::ConsumePendingNews();
            }
            // digest 模式：保留 pending，等 digest 到点再取
        }

        if (cfg.digest_enabled && !cfg.realtime_enabled && do_digest) {
            auto pending = web3::ConsumePendingNews();
            if (!pending.empty()) {
                SpeakItems(pending, true);
            }
            next_digest = NowMs() + digest_interval_ms;
        }

        if (do_full) {
            btc_ok = web3::RefreshBalances();
            evm_ok = web3::RefreshEvmBalances();
            price_ok = web3::RefreshPrices();
            next_full = NowMs() + ((btc_ok && evm_ok && price_ok) ? full_interval_ms : 60 * 1000);
        }

        first = false;

        // 计算下次唤醒时间
        int64_t next = next_full;
        if (cfg.realtime_enabled || cfg.digest_enabled) {
            next = std::min(next, next_news);
        } else {
            // 没开播报时，新闻跟全量一起慢慢刷
            next = std::min(next, next_news);
        }
        if (cfg.digest_enabled && !cfg.realtime_enabled) {
            if (next_digest == 0) next_digest = NowMs() + digest_interval_ms;
            next = std::min(next, next_digest);
        }
        int64_t wait_ms = next - NowMs();
        if (wait_ms < 1000) wait_ms = 1000;
        if (wait_ms > full_interval_ms) wait_ms = full_interval_ms;

        if (!news_ok && do_news) {
            // 新闻失败，1 分钟后重试
            if (wait_ms > 60 * 1000) wait_ms = 60 * 1000;
        }

        if (xSemaphoreTake(g_wake, pdMS_TO_TICKS((uint32_t)wait_ms)) == pdTRUE) {
            // 手动刷新：尽快全量刷新一次
            next_full = 0;
            next_news = 0;
            // digest 不强制提前
            vTaskDelay(pdMS_TO_TICKS(300));
        }
    }
}

}  // namespace

namespace web3 {

void StartBackgroundTask() {
    if (g_wake != nullptr) {
        return;
    }
    g_wake = xSemaphoreCreateBinary();
    xTaskCreate(SyncTask, "web3_sync", 8192, nullptr, 3, nullptr);
}

void RequestRefresh() {
    if (g_wake != nullptr) {
        xSemaphoreGive(g_wake);
    }
}

}  // namespace web3
