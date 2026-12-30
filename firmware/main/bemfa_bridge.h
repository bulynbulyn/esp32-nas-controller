#pragma once

#include <stdbool.h>

#include "esp_err.h"

/*
 * Optional Bemfa (bemfa.com) MQTT bridge. It exposes the NAS power switch
 * (and optionally FN Connect) to the Mi Home app through Bemfa's Mi Home
 * integration, so Xiao Ai can control it.
 *
 * Configure BEMFA_UID and at least one BEMFA_TOPIC_* in main/secrets.h.
 * When no Bemfa credential is configured this module is a no-op.
 */
esp_err_t bemfa_bridge_start(void);
void bemfa_bridge_tick(void);
bool bemfa_bridge_is_enabled(void);
bool bemfa_bridge_is_connected(void);
