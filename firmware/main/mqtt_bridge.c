#include "mqtt_bridge.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "cJSON.h"
#include "esp_log.h"
#include "mqtt_client.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app_config.h"
#include "event_log.h"
#include "nas_ctl.h"
#include "time_sync.h"
#include "wifi_mgr.h"

#ifndef MQTT_BROKER_URI

esp_err_t mqtt_bridge_start(void)
{
    return ESP_OK;
}

void mqtt_bridge_tick(void)
{
}

#else

#include "esp_crt_bundle.h"
#include "esp_mac.h"

#define TAG "mqtt"
#define MQTT_TOPIC_LEN          160
#define MQTT_RX_BUF_LEN         512
#define MQTT_RESULT_QUEUE_LEN   6
#define MQTT_RESULT_MSG_LEN     96

typedef struct {
    bool ok;
    char action[32];
    char message[MQTT_RESULT_MSG_LEN];
} mqtt_result_t;

typedef enum {
    CMD_UNKNOWN = 0,
    CMD_POWER_ON,
    CMD_POWER_OFF,
    CMD_FN_ON,
    CMD_FN_OFF,
    CMD_STATUS,
} mqtt_command_t;

static esp_mqtt_client_handle_t s_client;
static QueueHandle_t s_result_queue;
static bool s_started;
static volatile bool s_connected;
static volatile bool s_force_status;
static char s_client_id[48];
static char s_cmd_topic[MQTT_TOPIC_LEN];
static char s_status_topic[MQTT_TOPIC_LEN];
static char s_result_topic[MQTT_TOPIC_LEN];
static char s_rx_buf[MQTT_RX_BUF_LEN];
static size_t s_rx_len;
static bool s_rx_overflow;
static char s_last_signature[64];
static int64_t s_next_status_ms;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool build_topics(void)
{
    int n1 = snprintf(s_cmd_topic, sizeof(s_cmd_topic), "%s/cmd", MQTT_TOPIC_PREFIX);
    int n2 = snprintf(s_status_topic, sizeof(s_status_topic), "%s/status", MQTT_TOPIC_PREFIX);
    int n3 = snprintf(s_result_topic, sizeof(s_result_topic), "%s/result", MQTT_TOPIC_PREFIX);
    return n1 > 0 && n1 < (int)sizeof(s_cmd_topic) &&
           n2 > 0 && n2 < (int)sizeof(s_status_topic) &&
           n3 > 0 && n3 < (int)sizeof(s_result_topic);
}

static bool token_matches(const char *token)
{
    return token != NULL && MQTT_CMD_TOKEN[0] != '\0' &&
           strcmp(token, MQTT_CMD_TOKEN) == 0;
}

static mqtt_command_t parse_action(const char *action)
{
    if (strcmp(action, "on") == 0 ||
        strcmp(action, "power_on") == 0 ||
        strcmp(action, "nas_on") == 0) {
        return CMD_POWER_ON;
    }
    if (strcmp(action, "off") == 0 ||
        strcmp(action, "power_off") == 0 ||
        strcmp(action, "nas_off") == 0) {
        return CMD_POWER_OFF;
    }
    if (strcmp(action, "fnconnect_on") == 0 ||
        strcmp(action, "fnconnect") == 0 ||
        strcmp(action, "fn_on") == 0) {
        return CMD_FN_ON;
    }
    if (strcmp(action, "fnconnect_off") == 0 ||
        strcmp(action, "fn_off") == 0) {
        return CMD_FN_OFF;
    }
    if (strcmp(action, "status") == 0) {
        return CMD_STATUS;
    }
    return CMD_UNKNOWN;
}

static void queue_result(bool ok, const char *action, const char *message)
{
    if (s_result_queue == NULL) {
        return;
    }
    mqtt_result_t result;
    memset(&result, 0, sizeof(result));
    result.ok = ok;
    snprintf(result.action, sizeof(result.action), "%s", action != NULL ? action : "");
    snprintf(result.message, sizeof(result.message), "%s", message != NULL ? message : "");
    xQueueSend(s_result_queue, &result, 0);
}

static void handle_command(char *payload, size_t len)
{
    (void)len;
    char action[32] = "";
    char token[128] = "";
    bool parsed = false;

    if (payload[0] == '{') {
        cJSON *root = cJSON_Parse(payload);
        if (root == NULL) {
            queue_result(false, "", "invalid json");
            return;
        }
        cJSON *j_action = cJSON_GetObjectItemCaseSensitive(root, "action");
        cJSON *j_token = cJSON_GetObjectItemCaseSensitive(root, "token");
        if (cJSON_IsString(j_action) && j_action->valuestring != NULL) {
            snprintf(action, sizeof(action), "%s", j_action->valuestring);
        }
        if (cJSON_IsString(j_token) && j_token->valuestring != NULL) {
            snprintf(token, sizeof(token), "%s", j_token->valuestring);
        }
        cJSON_Delete(root);
        parsed = action[0] != '\0' && token[0] != '\0';
    } else {
        char *save = NULL;
        char *a = strtok_r(payload, " \t\r\n", &save);
        char *t = strtok_r(NULL, " \t\r\n", &save);
        if (a != NULL) {
            snprintf(action, sizeof(action), "%s", a);
        }
        if (t != NULL) {
            snprintf(token, sizeof(token), "%s", t);
        }
        parsed = action[0] != '\0' && token[0] != '\0';
    }

    if (!parsed) {
        queue_result(false, action, "expected action and token");
        return;
    }
    if (!token_matches(token)) {
        ESP_LOGW(TAG, "command rejected: invalid token");
        queue_result(false, action, "invalid token");
        return;
    }

    mqtt_command_t command = parse_action(action);
    if (command == CMD_UNKNOWN) {
        queue_result(false, action, "unknown action");
        return;
    }
    if (command == CMD_STATUS) {
        s_force_status = true;
        queue_result(true, action, "status queued");
        return;
    }

    esp_err_t err;
    switch (command) {
    case CMD_POWER_ON:
        err = nas_ctl_request_power(true);
        break;
    case CMD_POWER_OFF:
        err = nas_ctl_request_power(false);
        break;
    case CMD_FN_ON:
        err = nas_ctl_request_fnconnect(true);
        break;
    case CMD_FN_OFF:
        err = nas_ctl_request_fnconnect(false);
        break;
    default:
        err = ESP_ERR_INVALID_ARG;
        break;
    }

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "command accepted: %s", action);
        event_log_add("收到 MQTT 指令：%s", action);
        queue_result(true, action, "queued");
    } else {
        ESP_LOGW(TAG, "command rejected (busy or offline): %s", action);
        queue_result(false, action, "rejected: busy or offline");
    }
}

static void handle_mqtt_data(esp_mqtt_event_handle_t event)
{
    if (event->topic == NULL || event->topic_len != (int)strlen(s_cmd_topic) ||
        memcmp(event->topic, s_cmd_topic, (size_t)event->topic_len) != 0) {
        return;
    }
    if (event->retain) {
        ESP_LOGI(TAG, "ignoring retained command");
        return;
    }

    if (event->current_data_offset == 0) {
        s_rx_len = 0;
        s_rx_overflow = false;
    }
    if (event->current_data_offset != (int)s_rx_len) {
        s_rx_len = 0;
        s_rx_overflow = true;
    }
    if (!s_rx_overflow) {
        if (s_rx_len + (size_t)event->data_len + 1 >= sizeof(s_rx_buf)) {
            s_rx_overflow = true;
        } else {
            memcpy(s_rx_buf + s_rx_len, event->data, (size_t)event->data_len);
            s_rx_len += (size_t)event->data_len;
            s_rx_buf[s_rx_len] = '\0';
        }
    }

    if (event->current_data_offset + event->data_len < event->total_data_len) {
        return;
    }
    if (s_rx_overflow) {
        queue_result(false, "", "payload too long");
    } else if (s_rx_len > 0) {
        handle_command(s_rx_buf, s_rx_len);
    }
    s_rx_len = 0;
    s_rx_overflow = false;
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        s_rx_len = 0;
        s_rx_overflow = false;
        ESP_LOGI(TAG, "connected; subscribing to %s", s_cmd_topic);
        event_log_add("MQTT 已连接");
        esp_mqtt_client_subscribe(event->client, s_cmd_topic, 1);
        s_force_status = true;
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (s_connected) {
            ESP_LOGW(TAG, "disconnected");
            event_log_add("MQTT 连接断开");
        }
        s_connected = false;
        break;
    case MQTT_EVENT_DATA:
        handle_mqtt_data(event);
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "transport error");
        break;
    default:
        break;
    }
}

static void state_signature(char *out, size_t out_len)
{
    bool desired_valid = false;
    bool desired = nas_ctl_desired_state(&desired_valid);
    snprintf(out, out_len, "%d|%d|%d|%d|%s",
             nas_ctl_is_online() ? 1 : 0,
             desired_valid ? 1 : 0,
             desired ? 1 : 0,
             wifi_mgr_is_connected() ? 1 : 0,
             nas_ctl_action_str());
}

static void publish_status(void)
{
    if (s_client == NULL || !s_connected) {
        return;
    }

    time_t now = time(NULL);
    struct tm tm_now;
    char timebuf[32] = "?";
    if (localtime_r(&now, &tm_now) != NULL) {
        if (strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &tm_now) == 0) {
            snprintf(timebuf, sizeof(timebuf), "?");
        }
    }

    bool desired_valid = false;
    bool desired = nas_ctl_desired_state(&desired_valid);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "bridge", "online");
    cJSON_AddBoolToObject(root, "nas_online", nas_ctl_is_online());
    cJSON_AddStringToObject(root, "desired",
                            !desired_valid ? "unknown" : (desired ? "on" : "off"));
    cJSON_AddStringToObject(root, "action", nas_ctl_action_str());
    cJSON_AddBoolToObject(root, "wifi_connected", wifi_mgr_is_connected());
    cJSON_AddBoolToObject(root, "time_valid", time_sync_is_valid());
    cJSON_AddStringToObject(root, "time", timebuf);
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddStringToObject(root, "fw_version", FW_VERSION);

    event_log_entry_t events[EVENT_LOG_CAPACITY];
    size_t event_count = event_log_snapshot(events, EVENT_LOG_CAPACITY);
    if (event_count > 0) {
        const event_log_entry_t *last = &events[event_count - 1];
        cJSON_AddStringToObject(root, "last_event_time", last->time);
        cJSON_AddStringToObject(root, "last_event", last->msg);
    }

    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (payload != NULL) {
        esp_mqtt_client_publish(s_client, s_status_topic, payload, 0, 1, 1);
        cJSON_free(payload);
    }
}

static void publish_result(const mqtt_result_t *result)
{
    if (s_client == NULL || !s_connected) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddBoolToObject(root, "ok", result->ok);
    cJSON_AddStringToObject(root, "action", result->action);
    cJSON_AddStringToObject(root, "message", result->message);
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (payload != NULL) {
        esp_mqtt_client_publish(s_client, s_result_topic, payload, 0, 1, 0);
        cJSON_free(payload);
    }
}

esp_err_t mqtt_bridge_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    if (!build_topics()) {
        ESP_LOGE(TAG, "MQTT topic prefix is too long");
        return ESP_ERR_INVALID_ARG;
    }
    if (s_result_queue == NULL) {
        s_result_queue = xQueueCreate(MQTT_RESULT_QUEUE_LEN, sizeof(mqtt_result_t));
        if (s_result_queue == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_client_id, sizeof(s_client_id), "fnos-nas-ctl-%02x%02x%02x",
             mac[3], mac[4], mac[5]);

    esp_mqtt_client_config_t config = { 0 };
    config.broker.address.uri = MQTT_BROKER_URI;
    config.credentials.client_id = s_client_id;
#ifdef MQTT_USERNAME
    if (MQTT_USERNAME[0] != '\0') {
        config.credentials.username = MQTT_USERNAME;
    }
#endif
#ifdef MQTT_PASSWORD
    if (MQTT_PASSWORD[0] != '\0') {
        config.credentials.authentication.password = MQTT_PASSWORD;
    }
#endif
    if (strncmp(MQTT_BROKER_URI, "mqtts://", 8) == 0) {
        config.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    }
    config.session.keepalive = 60;
    config.session.last_will.topic = s_status_topic;
    config.session.last_will.msg = "{\"bridge\":\"offline\"}";
    config.session.last_will.qos = 1;
    config.session.last_will.retain = 1;
    config.network.reconnect_timeout_ms = 5000;
    config.network.timeout_ms = 10000;

    s_client = esp_mqtt_client_init(&config);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return ESP_FAIL;
    }

    esp_err_t err = esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                                   mqtt_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_register_event failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        return err;
    }

    err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_start failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        return err;
    }

    s_started = true;
    ESP_LOGI(TAG, "MQTT bridge started: broker=%s topic=%s",
             MQTT_BROKER_URI, MQTT_TOPIC_PREFIX);
    event_log_add("MQTT 远程控制已启动");
    return ESP_OK;
}

void mqtt_bridge_tick(void)
{
    if (!s_started || s_client == NULL) {
        return;
    }
    int64_t now = now_ms();

    if (!s_connected) {
        return;
    }

    mqtt_result_t result;
    while (s_result_queue != NULL &&
           xQueueReceive(s_result_queue, &result, 0) == pdTRUE) {
        publish_result(&result);
    }

    char signature[sizeof(s_last_signature)];
    state_signature(signature, sizeof(signature));
    if (s_force_status || strcmp(signature, s_last_signature) != 0 ||
        now >= s_next_status_ms) {
        publish_status();
        s_force_status = false;
        snprintf(s_last_signature, sizeof(s_last_signature), "%s", signature);
        s_next_status_ms = now + MQTT_STATUS_INTERVAL_MS;
    }
}

#endif
