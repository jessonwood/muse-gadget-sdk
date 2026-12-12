/*
 * Wi-Fi SNTP time synchronization feeding muse_clock.
 */
#include "sntp_sync.h"

#include <stdbool.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_ENABLED
#include "muse_clock.h"
#endif

static const char *TAG = "link.sntp";
static bool s_started = false;

/* Default UTC+8 (+480 min) when no timezone has been configured yet. */
#define DEFAULT_UTC_OFFSET_MIN 480

static void on_sntp_sync(struct timeval *tv) {
    if (!tv) return;
#if CONFIG_MUSE_ENABLED
    int64_t cur_ms = 0;
    int16_t off = 0;
    uint8_t flags = 0;
    muse_clock_get(&cur_ms, &off, &flags);
    /* First sync with unset timezone/flags: default to UTC+8, 24-hour clock. */
    if (off == 0 && flags == 0) {
        off = DEFAULT_UTC_OFFSET_MIN;
        flags = 1;
    } else {
        flags |= 1; /* 24-hour clock */
    }
    int64_t unix_ms = (int64_t)tv->tv_sec * 1000LL + tv->tv_usec / 1000LL;
    muse_clock_set(unix_ms, true, off, true, flags, true);
    ESP_LOGI(TAG, "SNTP synced: unix_s=%lld tz=%+d min", (long long)tv->tv_sec, (int)off);
#else
    ESP_LOGI(TAG, "SNTP synced: unix_s=%lld", (long long)tv->tv_sec);
#endif
}

void sntp_sync_start(void) {
    if (s_started) return;
    s_started = true;
#if defined(CONFIG_LWIP_SNTP_MAX_SERVERS) && CONFIG_LWIP_SNTP_MAX_SERVERS >= 2
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        2, ESP_SNTP_SERVER_LIST("ntp.aliyun.com", "pool.ntp.org"));
#else
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
#endif
    cfg.sync_cb = on_sntp_sync;
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP init failed: %s", esp_err_to_name(err));
        s_started = false;
    } else {
        ESP_LOGI(TAG, "SNTP started (ntp.aliyun.com, pool.ntp.org)");
    }
}

void sntp_sync_update_tz(int16_t offset_min) {
#if CONFIG_MUSE_ENABLED
    if (offset_min < -720 || offset_min > 840) return;
    int64_t cur_ms = 0;
    int16_t cur_off = 0;
    uint8_t flags = 0;
    muse_clock_get(&cur_ms, &cur_off, &flags);
    if (cur_ms == INT64_MIN) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        if (tv.tv_sec < 1700000000LL) return; /* clock not synced yet */
        cur_ms = (int64_t)tv.tv_sec * 1000LL + tv.tv_usec / 1000LL;
    }
    if (cur_off != offset_min || !(flags & 1)) {
        muse_clock_set(cur_ms, true, offset_min, true, (uint8_t)(flags | 1), true);
        ESP_LOGI(TAG, "timezone updated from weather: %+d min", (int)offset_min);
    }
#else
    (void)offset_min;
#endif
}
