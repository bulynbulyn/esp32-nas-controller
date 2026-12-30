#pragma once

#include "esp_err.h"

/*
 * Start the MQTT client after Wi-Fi is connected. When MQTT_BROKER_URI is not
 * defined in secrets.h this is a no-op and returns ESP_OK.
 */
esp_err_t mqtt_bridge_start(void);

/* Call periodically from the main loop to publish status and command results. */
void mqtt_bridge_tick(void);
