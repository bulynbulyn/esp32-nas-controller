#include "time_sync.h"

#include <stdlib.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_sntp.h"
#include "sdkconfig.h"

#include "app_config.h"
#include "event_log.h"

static const char *TAG = "time";
static bool s_started;

static void log_local_time(const char *prefix, time_t t)
{
    struct tm tm;
    if (localtime_r(&t, &tm) == NULL) {
        return;
    }
    ESP_LOGI(TAG, "%s %04d-%02d-%02d %02d:%02d:%02d",
             prefix,
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static void time_sync_notification_cb(struct timeval *tv)
{
    time_t t = tv ? tv->tv_sec : time(NULL);
    log_local_time("SNTP synchronized:", t);

    struct tm tm;
    if (localtime_r(&t, &tm) != NULL) {
        event_log_add("时间已同步：%04d-%02d-%02d %02d:%02d:%02d",
                      tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                      tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
}

void time_sync_init(void)
{
    setenv("TZ", TIMEZONE_POSIX, 1);
    tzset();
}

void time_sync_start(void)
{
    if (s_started) {
        return;
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, NTP_SERVER_1);
#if CONFIG_LWIP_SNTP_MAX_SERVERS > 1
    esp_sntp_setservername(1, NTP_SERVER_2);
#endif
#if CONFIG_LWIP_SNTP_MAX_SERVERS > 2
    esp_sntp_setservername(2, NTP_SERVER_3);
#endif
    sntp_set_time_sync_notification_cb(time_sync_notification_cb);
    esp_sntp_init();
    s_started = true;
    ESP_LOGI(TAG, "SNTP started (%s, %s, %s)",
             NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);
}

bool time_sync_is_valid(void)
{
    /* A sane timestamp is anything after 2023-11-14. */
    return time(NULL) > 1700000000;
}
