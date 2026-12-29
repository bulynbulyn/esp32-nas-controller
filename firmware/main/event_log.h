#pragma once

#include <stddef.h>

#define EVENT_LOG_CAPACITY  16
#define EVENT_LOG_MSG_LEN   96

typedef struct {
    char time[24];
    char msg[EVENT_LOG_MSG_LEN];
} event_log_entry_t;

void event_log_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
size_t event_log_snapshot(event_log_entry_t *out, size_t max);
