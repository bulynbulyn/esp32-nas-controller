#include "wifi_mgr.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#include "app_config.h"
#include "event_log.h"

static const char *TAG = "wifi";

static volatile bool s_started;
static volatile bool s_connected;
static volatile bool s_associated;
static int64_t s_last_attempt_ms;
static char s_ip[16] = "0.0.0.0";

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT) {
        switch (event_id) {
        case WIFI_EVENT_STA_START:
            s_started = true;
            s_last_attempt_ms = now_ms();
            ESP_LOGI(TAG, "STA started, connecting to SSID '%s'", WIFI_SSID);
            esp_wifi_connect();
            break;

        case WIFI_EVENT_STA_CONNECTED:
            s_associated = true;
            break;

        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *event =
                (wifi_event_sta_disconnected_t *)event_data;
            s_connected = false;
            s_associated = false;
            s_last_attempt_ms = now_ms();
            ESP_LOGW(TAG, "disconnected (reason=%d), will retry",
                     event ? event->reason : -1);
            break;
        }

        default:
            break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_connected = true;
        s_associated = true;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "got IP %s", s_ip);
        event_log_add("Wi-Fi 已连接，IP %s", s_ip);
    }
}

void wifi_mgr_init(void)
{
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    if (netif == NULL) {
        ESP_LOGE(TAG, "failed to create default WiFi STA netif");
        return;
    }
    esp_err_t hostname_err = esp_netif_set_hostname(netif, DEVICE_HOSTNAME);
    if (hostname_err != ESP_OK) {
        ESP_LOGW(TAG, "failed to set DHCP hostname: %s", esp_err_to_name(hostname_err));
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));
    snprintf((char *)wifi_cfg.sta.ssid, sizeof(wifi_cfg.sta.ssid), "%s", WIFI_SSID);
    snprintf((char *)wifi_cfg.sta.password, sizeof(wifi_cfg.sta.password), "%s",
             WIFI_PASSWORD);
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wifi_cfg.sta.pmf_cfg.capable = true;
    wifi_cfg.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* This device is powered continuously; disable modem sleep for reliability. */
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps failed: %s", esp_err_to_name(ps_err));
    }
}

void wifi_mgr_tick(void)
{
    if (!s_started || s_connected || s_associated) {
        return;
    }

    int64_t now = now_ms();
    if (now - s_last_attempt_ms >= WIFI_RETRY_INTERVAL_MS) {
        s_last_attempt_ms = now;
        ESP_LOGI(TAG, "retrying Wi-Fi connection");
        esp_wifi_connect();
    }
}

bool wifi_mgr_is_connected(void)
{
    return s_connected;
}

const char *wifi_mgr_ip_str(void)
{
    return s_ip;
}

int wifi_mgr_get_rssi(void)
{
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return ap_info.rssi;
    }
    return -127;
}
