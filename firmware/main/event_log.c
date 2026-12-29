#include "event_log.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "esp_timer.h"

static event_log_entry_t s_entries[EVENT_LOG_CAPACITY];
static size_t s_head;   /* next write slot */
static size_t s_count;
static portMUX_TYPE s_log_lock = portMUX_INITIALIZER_UNLOCKED;

void event_log_add(const char *fmt, ...)
{
    event_log_entry_t entry;
    memset(&entry, 0, sizeof(entry));

    time_t now = time(NULL);
    if (now > 1700000000) {
        struct tm tm;
        if (localtime_r(&now, &tm) != NULL) {
            strftime(entry.time, sizeof(entry.time), "%m-%d %H:%M:%S", &tm);
        }
    }
    if (entry.time[0] == '\0') {
        snprintf(entry.time, sizeof(entry.time), "运行 %u 秒",
                 (unsigned)(esp_timer_get_time() / 1000000));
    }

    va_list args;
    va_start(args, fmt);
    vsnprintf(entry.msg, sizeof(entry.msg), fmt, args);
    va_end(args);

    taskENTER_CRITICAL(&s_log_lock);
    s_entries[s_head] = entry;
    s_head = (s_head + 1) % EVENT_LOG_CAPACITY;
    if (s_count < EVENT_LOG_CAPACITY) {
        s_count++;
    }
    taskEXIT_CRITICAL(&s_log_lock);
}

size_t event_log_snapshot(event_log_entry_t *out, size_t max)
{
    if (out == NULL || max == 0) {
        return 0;
    }

    taskENTER_CRITICAL(&s_log_lock);
    size_t n = s_count < max ? s_count : max;
    size_t oldest = (s_head + EVENT_LOG_CAPACITY - s_count) % EVENT_LOG_CAPACITY;
    oldest = (oldest + (s_count - n)) % EVENT_LOG_CAPACITY;
    for (size_t i = 0; i < n; i++) {
        out[i] = s_entries[(oldest + i) % EVENT_LOG_CAPACITY];
    }
    taskEXIT_CRITICAL(&s_log_lock);
    return n;
}
