#pragma once

#include <stdbool.h>

void wifi_mgr_init(void);
void wifi_mgr_tick(void);
bool wifi_mgr_is_connected(void);
const char *wifi_mgr_ip_str(void);
int wifi_mgr_get_rssi(void);
