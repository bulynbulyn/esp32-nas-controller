#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "mdns.h"
#include "nvs_flash.h"

#include "app_config.h"
#include "bemfa_bridge.h"
#include "event_log.h"
#include "mqtt_bridge.h"
#include "nas_ctl.h"
#include "time_sync.h"
#include "web_server.h"
#include "wifi_mgr.h"

static const char *TAG = "main";
static bool s_led_level;

static void led_set(bool on)
{
    int level = on ? STATUS_LED_ACTIVE_LEVEL : !STATUS_LED_ACTIVE_LEVEL;
    gpio_set_level(STATUS_LED_GPIO, level);
    s_led_level = on;
}

static void led_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << STATUS_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    led_set(false);
}

static void led_tick(bool blink)
{
    if (blink) {
        led_set(!s_led_level);
    } else {
        led_set(nas_ctl_is_online());
    }
}

static void mark_ota_image_valid_if_pending(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running == NULL ||
        esp_ota_get_state_partition(running, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }

    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "new OTA image marked valid");
        event_log_add("新固件已校验，已取消回滚");
    } else {
        ESP_LOGW(TAG, "failed to mark OTA image valid: %s", esp_err_to_name(err));
    }
}

static esp_err_t start_mdns(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        return err;
    }
    err = mdns_hostname_set(DEVICE_HOSTNAME);
    if (err == ESP_OK) {
        err = mdns_instance_name_set(DEVICE_HOSTNAME);
    }
    if (err == ESP_OK) {
        err = mdns_service_add(DEVICE_HOSTNAME, "_http", "_tcp",
                               WEB_SERVER_PORT, NULL, 0);
    }
    if (err != ESP_OK) {
        mdns_free();
    }
    return err;
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    time_sync_init();
    event_log_add("设备已启动");
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_mgr_init();
    nas_ctl_init();
    led_init();

    ESP_LOGI(TAG, "FNOS NAS controller booted; target=%s:%d",
             NAS_IP_ADDR, NAS_SSH_PORT);

    bool web_started = false;
    bool mqtt_started = false;
    bool bemfa_started = false;
    bool mdns_started = false;
    bool ota_valid_checked = false;
    int64_t next_led_ms = 0;
    int64_t next_mdns_retry_ms = 0;
    while (1) {
        wifi_mgr_tick();
        if (wifi_mgr_is_connected()) {
            time_sync_start();
            if (!web_started) {
                if (web_server_start() == ESP_OK) {
                    web_started = true;
                    ESP_LOGI(TAG, "web UI ready at http://%s/", wifi_mgr_ip_str());
                    event_log_add("网页服务已就绪：http://%s/", wifi_mgr_ip_str());
                }
            }
            if (!mqtt_started) {
                if (mqtt_bridge_start() == ESP_OK) {
                    mqtt_started = true;
                }
            }
            if (!bemfa_started) {
                if (bemfa_bridge_start() == ESP_OK) {
                    bemfa_started = true;
                }
            }
            if (!mdns_started && web_started) {
                int64_t mdns_now = esp_timer_get_time() / 1000;
                if (mdns_now >= next_mdns_retry_ms) {
                    esp_err_t mdns_err = start_mdns();
                    if (mdns_err == ESP_OK) {
                        mdns_started = true;
                        ESP_LOGI(TAG, "mDNS ready at http://%s.local/", DEVICE_HOSTNAME);
                        event_log_add("mDNS 已就绪：http://%s.local/", DEVICE_HOSTNAME);
                    } else {
                        ESP_LOGW(TAG, "mDNS start failed: %s", esp_err_to_name(mdns_err));
                        next_mdns_retry_ms = mdns_now + 10000;
                    }
                }
            }
            if (!ota_valid_checked && time_sync_is_valid()) {
                mark_ota_image_valid_if_pending();
                ota_valid_checked = true;
            }
        }
        nas_ctl_tick();
        web_server_tick();
        mqtt_bridge_tick();
        bemfa_bridge_tick();

        int64_t now = esp_timer_get_time() / 1000;
        if (now >= next_led_ms) {
            bool blink = !wifi_mgr_is_connected()
                      || !time_sync_is_valid()
                      || nas_ctl_is_busy();
            led_tick(blink);
            next_led_ms = now + 500;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}
