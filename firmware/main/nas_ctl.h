#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "app_config.h"

void nas_ctl_init(void);
void nas_ctl_tick(void);
bool nas_ctl_is_busy(void);
bool nas_ctl_is_online(void);
bool nas_ctl_desired_state(bool *valid);
const char *nas_ctl_action_str(void);

typedef struct {
    bool schedule_paused;
    bool skip_next_off;
    bool hold_on_active;
    int64_t hold_on_until;
    int64_t hold_on_remaining_s;
} nas_override_state_t;

typedef struct {
    bool valid;
    bool power_on;
    int64_t when;
    int64_t in_seconds;
} nas_next_action_t;

size_t nas_ctl_get_rules(nas_schedule_rule_t *out, size_t max);
esp_err_t nas_ctl_set_rules(const nas_schedule_rule_t *rules, size_t count);
esp_err_t nas_ctl_request_power(bool on);
esp_err_t nas_ctl_request_fnconnect(bool on);

void nas_ctl_get_overrides(nas_override_state_t *out);
bool nas_ctl_get_next_action(nas_next_action_t *out);
esp_err_t nas_ctl_set_skip_next_off(bool enabled);
esp_err_t nas_ctl_set_schedule_paused(bool paused);
esp_err_t nas_ctl_set_hold_on_seconds(uint32_t seconds);
bool nas_ctl_manual_off_pending(int64_t *remaining_s);
esp_err_t nas_ctl_cancel_manual_off(void);
