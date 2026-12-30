#include "bemfa_bridge.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "mqtt_client.h"

#include "app_config.h"
#include "event_log.h"
#include "nas_ctl.h"

#define TAG "bemfa"

#define BEMFA_TOPIC_MAX_LEN      64
#define BEMFA_UP_TOPIC_LEN       (BEMFA_TOPIC_MAX_LEN + 4)
#define BEMFA_CMD_QUEUE_LEN      4

#define BEMFA_STR_(x)            #x
#define BEMFA_STR(x)             BEMFA_STR_(x)

#if BEMFA_USE_TLS
#include "esp_crt_bundle.h"
#define BEMFA_BROKER_URI         "mqtts://" BEMFA_HOST ":" BEMFA_STR(BEMFA_MQTT_PORT_TLS)
#define BEMFA_TRANSPORT_NAME     "MQTT over TLS"
#else
#define BEMFA_BROKER_URI         "mqtt://" BEMFA_HOST ":" BEMFA_STR(BEMFA_MQTT_PORT_PLAIN)
#define BEMFA_TRANSPORT_NAME     "MQTT plain"
#endif

typedef enum {
    BEMFA_TARGET_POWER = 0,
    BEMFA_TARGET_FNCONNECT,
} bemfa_target_t;

typedef struct {
    bemfa_target_t target;
    bool on;
} bemfa_cmd_t;

static esp_mqtt_client_handle_t s_client;
static QueueHandle_t s_cmd_queue;
static bool s_started;
static bool s_enabled;
static volatile bool s_connected;
static char s_power_topic[BEMFA_TOPIC_MAX_LEN + 1];
static char s_fn_topic[BEMFA_TOPIC_MAX_LEN + 1];
static bool s_power_topic_set;
static bool s_fn_topic_set;

/* The fields below are only touched from the main loop (bemfa_bridge_tick). */
static bool s_was_connected;
static bool s_last_power_valid;
static bool s_last_power_on;
static bool s_power_resync_needed;
static int64_t s_power_on_grace_until_ms;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool topic_is_valid(const char *topic)
{
    size_t len = strlen(topic);
    if (len < 4 || len > BEMFA_TOPIC_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = topic[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_';
        if (!ok) {
            return false;
        }
    }
    return strcmp(topic + len - 3, "006") == 0;
}

static bool topic_matches(const char *topic, int topic_len, const char *expected)
{
    return topic != NULL && topic_len > 0 &&
           topic_len == (int)strlen(expected) &&
           memcmp(topic, expected, (size_t)topic_len) == 0;
}

static bool publish_power_state(bool on)
{
    if (s_client == NULL || !s_connected) {
        return false;
    }
    char up_topic[BEMFA_UP_TOPIC_LEN];
    int n = snprintf(up_topic, sizeof(up_topic), "%s/up", s_power_topic);
    if (n <= 0 || n >= (int)sizeof(up_topic)) {
        return false;
    }
    int msg_id = esp_mqtt_client_publish(s_client, up_topic, on ? "on" : "off", 0, 1, 0);
    if (msg_id < 0) {
        ESP_LOGW(TAG, "failed to report power state");
        return false;
    }
    return true;
}

static void execute_command(const bemfa_cmd_t *cmd)
{
    if (cmd->target == BEMFA_TARGET_POWER) {
        esp_err_t err = nas_ctl_request_power(cmd->on);
        if (err == ESP_OK) {
            event_log_add(cmd->on ? "收到巴法云指令：NAS 开机" : "收到巴法云指令：NAS 关机");
            if (cmd->on) {
                s_power_on_grace_until_ms = now_ms() + BEMFA_POWER_ON_GRACE_MS;
            } else {
                s_power_on_grace_until_ms = 0;
            }
        } else {
            event_log_add("巴法云指令被忽略（当前有动作在执行）");
        }
        /*
         * The cloud may toggle the Mi Home switch optimistically when the
         * command is sent. Always resync the real state afterwards.
         */
        s_power_resync_needed = true;
        return;
    }

    if (cmd->target == BEMFA_TARGET_FNCONNECT) {
        esp_err_t err = nas_ctl_request_fnconnect(cmd->on);
        if (err == ESP_OK) {
            event_log_add(cmd->on ? "收到巴法云指令：开启 FN Connect"
                                  : "收到巴法云指令：关闭 FN Connect");
        } else {
            event_log_add("巴法云指令被忽略（当前有动作在执行）");
        }
    }
}

static void handle_mqtt_data(const esp_mqtt_event_handle_t event)
{
    if (event->topic == NULL || event->data == NULL || event->data_len <= 0) {
        return;
    }
    if (event->current_data_offset != 0 || event->data_len < event->total_data_len) {
        ESP_LOGW(TAG, "fragmented command ignored");
        return;
    }

    bool is_power = s_power_topic_set &&
                    topic_matches(event->topic, event->topic_len, s_power_topic);
    bool is_fn = s_fn_topic_set &&
                 topic_matches(event->topic, event->topic_len, s_fn_topic);
    if (!is_power && !is_fn) {
        return;
    }
    if (event->retain) {
        ESP_LOGI(TAG, "ignoring retained command");
        return;
    }

    bool on;
    if (event->data_len == 2 && memcmp(event->data, "on", 2) == 0) {
        on = true;
    } else if (event->data_len == 3 && memcmp(event->data, "off", 3) == 0) {
        on = false;
    } else {
        ESP_LOGW(TAG, "unsupported command payload (%d bytes)", (int)event->data_len);
        return;
    }

    bemfa_cmd_t cmd = {
        .target = is_power ? BEMFA_TARGET_POWER : BEMFA_TARGET_FNCONNECT,
        .on = on,
    };
    if (s_cmd_queue == NULL || xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue is full");
    }
}

static void subscribe_topic(const char *topic)
{
    if (s_client == NULL) {
        return;
    }
    if (esp_mqtt_client_subscribe(s_client, topic, 1) < 0) {
        ESP_LOGW(TAG, "failed to subscribe a command topic");
    }
}

static void bemfa_event_handler(void *handler_args, esp_event_base_t base,
                                int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "connected to Bemfa");
        event_log_add("巴法云已连接");
        if (s_power_topic_set) {
            subscribe_topic(s_power_topic);
        }
        if (s_fn_topic_set) {
            subscribe_topic(s_fn_topic);
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (s_connected) {
            ESP_LOGW(TAG, "disconnected from Bemfa");
            event_log_add("巴法云连接断开");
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

esp_err_t bemfa_bridge_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    bool want_power = BEMFA_TOPIC_POWER[0] != '\0';
    bool want_fn = BEMFA_TOPIC_FN[0] != '\0';
    if (BEMFA_UID[0] == '\0' || (!want_power && !want_fn)) {
        ESP_LOGI(TAG, "disabled (BEMFA_UID or topics not configured)");
        return ESP_OK;
    }

    if (strlen(BEMFA_UID) > 128) {
        ESP_LOGE(TAG, "BEMFA_UID is too long");
        return ESP_OK;
    }
    if (want_power && !topic_is_valid(BEMFA_TOPIC_POWER)) {
        ESP_LOGE(TAG, "BEMFA_TOPIC_POWER must be 4..64 chars of [A-Za-z0-9_] and end with 006");
        return ESP_OK;
    }
    if (want_fn && !topic_is_valid(BEMFA_TOPIC_FN)) {
        ESP_LOGE(TAG, "BEMFA_TOPIC_FN must be 4..64 chars of [A-Za-z0-9_] and end with 006");
        return ESP_OK;
    }
    if (want_power && want_fn && strcmp(BEMFA_TOPIC_POWER, BEMFA_TOPIC_FN) == 0) {
        ESP_LOGE(TAG, "BEMFA_TOPIC_POWER and BEMFA_TOPIC_FN must be different");
        return ESP_OK;
    }

    if (want_power) {
        snprintf(s_power_topic, sizeof(s_power_topic), "%s", BEMFA_TOPIC_POWER);
    }
    if (want_fn) {
        snprintf(s_fn_topic, sizeof(s_fn_topic), "%s", BEMFA_TOPIC_FN);
    }
    s_power_topic_set = want_power;
    s_fn_topic_set = want_fn;

    if (s_cmd_queue == NULL) {
        s_cmd_queue = xQueueCreate(BEMFA_CMD_QUEUE_LEN, sizeof(bemfa_cmd_t));
        if (s_cmd_queue == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_mqtt_client_config_t config = { 0 };
    config.broker.address.uri = BEMFA_BROKER_URI;
    config.credentials.client_id = BEMFA_UID;
#if BEMFA_USE_TLS
    config.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    config.session.keepalive = 60;
    config.network.reconnect_timeout_ms = 5000;
    config.network.timeout_ms = 10000;

    s_client = esp_mqtt_client_init(&config);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return ESP_FAIL;
    }

    esp_err_t err = esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                                   bemfa_event_handler, NULL);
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

    s_enabled = true;
    s_started = true;
    ESP_LOGI(TAG, "bridge started (%s host=%s, %u topic(s))",
             BEMFA_TRANSPORT_NAME, BEMFA_HOST,
             (unsigned)(want_power + want_fn));
    event_log_add("巴法云远程控制已启动");
    return ESP_OK;
}

void bemfa_bridge_tick(void)
{
    if (!s_enabled || s_client == NULL) {
        return;
    }

    int64_t now = now_ms();
    bool connected = s_connected;
    if (connected && !s_was_connected) {
        s_last_power_valid = false;
    }
    s_was_connected = connected;

    bool handled = false;
    if (s_cmd_queue != NULL) {
        bemfa_cmd_t cmd;
        while (xQueueReceive(s_cmd_queue, &cmd, 0) == pdTRUE) {
            execute_command(&cmd);
            handled = true;
        }
    }
    if (handled) {
        /*
         * Let nas_ctl_tick() consume the request first so the new action
         * (for example the manual power-off countdown) is visible next tick.
         */
        return;
    }
    if (!connected || !s_power_topic_set) {
        return;
    }

    bool online = nas_ctl_is_online();
    bool manual_off_pending = nas_ctl_manual_off_pending(NULL);

    if (online) {
        s_power_on_grace_until_ms = 0;
    } else if (s_power_on_grace_until_ms > 0 && now >= s_power_on_grace_until_ms) {
        s_power_on_grace_until_ms = 0;
        s_power_resync_needed = true;
    }
    bool grace = !online && s_power_on_grace_until_ms > 0;

    if (manual_off_pending || grace) {
        /* Do not report "off" while a transition is in progress. */
        s_power_resync_needed = true;
    } else if (s_power_resync_needed || !s_last_power_valid ||
               s_last_power_on != online) {
        if (publish_power_state(online)) {
            s_last_power_valid = true;
            s_last_power_on = online;
            s_power_resync_needed = false;
        }
    }
}

bool bemfa_bridge_is_enabled(void)
{
    return s_enabled;
}

bool bemfa_bridge_is_connected(void)
{
    return s_enabled && s_connected;
}
