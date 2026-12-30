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

size_t nas_ctl_get_rules(nas_schedule_rule_t *out, size_t max);
esp_err_t nas_ctl_set_rules(const nas_schedule_rule_t *rules, size_t count);
esp_err_t nas_ctl_request_power(bool on);
esp_err_t nas_ctl_request_fnconnect(bool on);
