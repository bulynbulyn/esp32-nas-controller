#include "web_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"

#include "esp_err.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "cJSON.h"

#include "app_config.h"
#include "bemfa_bridge.h"
#include "event_log.h"
#include "mqtt_bridge.h"
#include "nas_ctl.h"
#include "time_sync.h"
#include "wifi_mgr.h"

#define TAG "web"
#define TOKEN_HEADER "X-Auth-Token"
#define OTA_CHUNK_SIZE 4096

extern const uint8_t web_page_html_start[] asm("_binary_web_page_html_start");

static httpd_handle_t s_server;
static bool s_started;
static volatile int64_t s_restart_at_ms;
static portMUX_TYPE s_web_lock = portMUX_INITIALIZER_UNLOCKED;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void schedule_restart(int64_t delay_ms)
{
    taskENTER_CRITICAL(&s_web_lock);
    s_restart_at_ms = now_ms() + delay_ms;
    taskEXIT_CRITICAL(&s_web_lock);
}

static bool token_ok(httpd_req_t *req)
{
    char token[96];
    if (WEB_TOKEN[0] == '\0') {
        return false;
    }
    if (httpd_req_get_hdr_value_str(req, TOKEN_HEADER, token, sizeof(token)) != ESP_OK) {
        return false;
    }
    return strcmp(token, WEB_TOKEN) == 0;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root, const char *status)
{
    if (root == NULL) {
        return httpd_resp_send_500(req);
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (out == NULL) {
        return httpd_resp_send_500(req);
    }
    if (status != NULL) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, out);
    cJSON_free(out);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", message);
    return send_json(req, root, status);
}

static esp_err_t read_body(httpd_req_t *req, char *buf, size_t buf_size)
{
    if (req->content_len == 0 || req->content_len >= buf_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t received = 0;
    int timeouts = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, buf + received, req->content_len - received);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 5) {
                return ESP_ERR_TIMEOUT;
            }
            continue;
        }
        if (ret <= 0) {
            return ESP_FAIL;
        }
        received += (size_t)ret;
        timeouts = 0;
    }
    buf[received] = '\0';
    return ESP_OK;
}

static cJSON *rules_to_json(void)
{
    nas_schedule_rule_t rules[NAS_MAX_RULES];
    size_t count = nas_ctl_get_rules(rules, NAS_MAX_RULES);
    cJSON *array = cJSON_CreateArray();
    if (array == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        if (item == NULL) {
            cJSON_Delete(array);
            return NULL;
        }
        cJSON_AddNumberToObject(item, "days", rules[i].days);
        cJSON_AddNumberToObject(item, "hour", rules[i].hour);
        cJSON_AddNumberToObject(item, "minute", rules[i].minute);
        cJSON_AddStringToObject(item, "action",
                                rules[i].action == NAS_ACTION_ON ? "on" : "off");
        cJSON_AddItemToArray(array, item);
    }
    return array;
}

static bool parse_rule(cJSON *item, nas_schedule_rule_t *out)
{
    if (!cJSON_IsObject(item)) {
        return false;
    }
    cJSON *days = cJSON_GetObjectItemCaseSensitive(item, "days");
    cJSON *hour = cJSON_GetObjectItemCaseSensitive(item, "hour");
    cJSON *minute = cJSON_GetObjectItemCaseSensitive(item, "minute");
    cJSON *action = cJSON_GetObjectItemCaseSensitive(item, "action");
    if (!cJSON_IsNumber(days) || !cJSON_IsNumber(hour) ||
        !cJSON_IsNumber(minute) || !cJSON_IsString(action)) {
        return false;
    }

    double d = days->valuedouble;
    double h = hour->valuedouble;
    double m = minute->valuedouble;
    if ((double)(int)d != d || (double)(int)h != h || (double)(int)m != m) {
        return false;
    }
    if (d < 1 || d > 127 || h < 0 || h > 23 || m < 0 || m > 59) {
        return false;
    }

    if (strcmp(action->valuestring, "on") == 0) {
        out->action = NAS_ACTION_ON;
    } else if (strcmp(action->valuestring, "off") == 0) {
        out->action = NAS_ACTION_OFF;
    } else {
        return false;
    }
    out->days = (uint8_t)d;
    out->hour = (uint8_t)h;
    out->minute = (uint8_t)m;
    return true;
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)web_page_html_start, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        return send_error(req, "401 Unauthorized", "unauthorized");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_500(req);
    }

    time_t now = time(NULL);
    struct tm tm;
    char timebuf[32] = "?";
    if (localtime_r(&now, &tm) != NULL) {
        if (strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &tm) == 0) {
            snprintf(timebuf, sizeof(timebuf), "?");
        }
    }

    bool desired_valid = false;
    bool desired = nas_ctl_desired_state(&desired_valid);

    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "time", timebuf);
    cJSON_AddBoolToObject(root, "time_valid", time_sync_is_valid());
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddBoolToObject(root, "wifi_connected", wifi_mgr_is_connected());
    cJSON_AddStringToObject(root, "ip", wifi_mgr_ip_str());
    cJSON_AddStringToObject(root, "hostname", DEVICE_HOSTNAME);
    cJSON_AddNumberToObject(root, "rssi", wifi_mgr_get_rssi());
    cJSON_AddBoolToObject(root, "bemfa_enabled", bemfa_bridge_is_enabled());
    cJSON_AddBoolToObject(root, "bemfa_connected", bemfa_bridge_is_connected());
    cJSON_AddBoolToObject(root, "mqtt_enabled", mqtt_bridge_is_enabled());
    cJSON_AddBoolToObject(root, "mqtt_connected", mqtt_bridge_is_connected());
    cJSON_AddBoolToObject(root, "nas_online", nas_ctl_is_online());
    cJSON_AddStringToObject(root, "desired",
                            !desired_valid ? "unknown" : (desired ? "on" : "off"));
    cJSON_AddStringToObject(root, "action", nas_ctl_action_str());

    int64_t manual_off_remaining = 0;
    bool manual_off_pending = nas_ctl_manual_off_pending(&manual_off_remaining);
    cJSON_AddBoolToObject(root, "manual_off_pending", manual_off_pending);
    cJSON_AddNumberToObject(root, "manual_off_remaining_s",
                            (double)manual_off_remaining);

    nas_override_state_t ov;
    nas_ctl_get_overrides(&ov);
    cJSON *ov_json = cJSON_AddObjectToObject(root, "overrides");
    if (ov_json != NULL) {
        cJSON_AddBoolToObject(ov_json, "schedule_paused", ov.schedule_paused);
        cJSON_AddBoolToObject(ov_json, "skip_next_off", ov.skip_next_off);
        cJSON_AddBoolToObject(ov_json, "hold_on_active", ov.hold_on_active);
        cJSON_AddNumberToObject(ov_json, "hold_on_remaining_s",
                                (double)ov.hold_on_remaining_s);
        cJSON_AddNumberToObject(ov_json, "hold_on_until",
                                (double)ov.hold_on_until);
    }

    nas_next_action_t next_action;
    if (nas_ctl_get_next_action(&next_action)) {
        cJSON *na = cJSON_AddObjectToObject(root, "next_action");
        if (na != NULL) {
            cJSON_AddStringToObject(na, "action", next_action.power_on ? "on" : "off");
            cJSON_AddNumberToObject(na, "at", (double)next_action.when);
            cJSON_AddNumberToObject(na, "in_seconds", (double)next_action.in_seconds);
            time_t at = (time_t)next_action.when;
            struct tm at_tm;
            char at_buf[32] = "?";
            if (localtime_r(&at, &at_tm) != NULL) {
                if (strftime(at_buf, sizeof(at_buf), "%m-%d %H:%M", &at_tm) == 0) {
                    snprintf(at_buf, sizeof(at_buf), "?");
                }
            }
            cJSON_AddStringToObject(na, "time", at_buf);
        }
    } else {
        cJSON_AddNullToObject(root, "next_action");
    }

    cJSON_AddNumberToObject(root, "free_heap", esp_get_free_heap_size());
    cJSON_AddStringToObject(root, "fw_version", FW_VERSION);
    const esp_app_desc_t *app = esp_app_get_description();
    char build[40] = "?";
    if (app != NULL) {
        snprintf(build, sizeof(build), "%s %s", app->date, app->time);
    }
    cJSON_AddStringToObject(root, "build", build);
    const esp_partition_t *running = esp_ota_get_running_partition();
    cJSON_AddStringToObject(root, "partition", running != NULL ? running->label : "?");

    event_log_entry_t events[EVENT_LOG_CAPACITY];
    size_t event_count = event_log_snapshot(events, EVENT_LOG_CAPACITY);
    cJSON *event_array = cJSON_AddArrayToObject(root, "events");
    for (size_t i = 0; i < event_count; i++) {
        cJSON *event = cJSON_CreateObject();
        if (event == NULL) {
            break;
        }
        cJSON_AddStringToObject(event, "time", events[i].time);
        cJSON_AddStringToObject(event, "msg", events[i].msg);
        cJSON_AddItemToArray(event_array, event);
    }

    return send_json(req, root, NULL);
}

static esp_err_t schedule_get_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        return send_error(req, "401 Unauthorized", "unauthorized");
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *rules = rules_to_json();
    if (rules == NULL) {
        cJSON_Delete(root);
        return httpd_resp_send_500(req);
    }
    cJSON_AddItemToObject(root, "rules", rules);
    return send_json(req, root, NULL);
}

static esp_err_t schedule_post_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        return send_error(req, "401 Unauthorized", "unauthorized");
    }
    if (req->content_len == 0 || req->content_len > WEB_SCHEDULE_BODY_MAX) {
        return send_error(req, "400 Bad Request", "body too large or empty");
    }

    char *body = malloc(req->content_len + 1);
    if (body == NULL) {
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    esp_err_t read_err = read_body(req, body, req->content_len + 1);
    if (read_err != ESP_OK) {
        free(body);
        return send_error(req, "400 Bad Request", "body receive failed");
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "invalid json");
    }

    cJSON *rules_json = cJSON_GetObjectItemCaseSensitive(root, "rules");
    if (!cJSON_IsArray(rules_json)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "rules must be an array");
    }
    int count = cJSON_GetArraySize(rules_json);
    if (count < 1 || count > NAS_MAX_RULES) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "invalid rule count");
    }

    nas_schedule_rule_t rules[NAS_MAX_RULES];
    for (int i = 0; i < count; i++) {
        if (!parse_rule(cJSON_GetArrayItem(rules_json, i), &rules[i])) {
            cJSON_Delete(root);
            return send_error(req, "400 Bad Request", "invalid rule");
        }
    }
    cJSON_Delete(root);

    esp_err_t err = nas_ctl_set_rules(rules, (size_t)count);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "failed to save schedule");
    }

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "note",
                            "saved; new rules take effect from the next rule boundary");
    return send_json(req, resp, NULL);
}

static esp_err_t power_post_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        return send_error(req, "401 Unauthorized", "unauthorized");
    }
    char body[256];
    if (req->content_len == 0 || req->content_len >= sizeof(body)) {
        return send_error(req, "400 Bad Request", "invalid body");
    }
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return send_error(req, "400 Bad Request", "body receive failed");
    }

    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "invalid json");
    }
    cJSON *action = cJSON_GetObjectItemCaseSensitive(root, "action");
    bool on = false;
    bool cancel_off = false;
    if (cJSON_IsString(action) && strcmp(action->valuestring, "on") == 0) {
        on = true;
    } else if (cJSON_IsString(action) && strcmp(action->valuestring, "off") == 0) {
        on = false;
    } else if (cJSON_IsString(action) && strcmp(action->valuestring, "cancel_off") == 0) {
        cancel_off = true;
    } else {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "action must be on, off or cancel_off");
    }
    cJSON_Delete(root);

    if (cancel_off) {
        if (nas_ctl_cancel_manual_off() != ESP_OK) {
            return send_error(req, "409 Conflict", "no pending manual power-off");
        }
        cJSON *resp = cJSON_CreateObject();
        if (resp == NULL) {
            return httpd_resp_send_500(req);
        }
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddStringToObject(resp, "message", "manual power-off cancelled");
        return send_json(req, resp, NULL);
    }

    if (!wifi_mgr_is_connected()) {
        return send_error(req, "503 Service Unavailable", "wifi disconnected");
    }
    if (nas_ctl_request_power(on) != ESP_OK) {
        return send_error(req, "409 Conflict", "action already in progress");
    }

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "message",
                            on ? "manual action queued"
                               : "manual power-off countdown started");
    return send_json(req, resp, "202 Accepted");
}

static esp_err_t fnconnect_post_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        return send_error(req, "401 Unauthorized", "unauthorized");
    }
    char body[256];
    if (req->content_len == 0 || req->content_len >= sizeof(body)) {
        return send_error(req, "400 Bad Request", "invalid body");
    }
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return send_error(req, "400 Bad Request", "body receive failed");
    }

    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "invalid json");
    }
    cJSON *action = cJSON_GetObjectItemCaseSensitive(root, "action");
    bool on;
    if (cJSON_IsString(action) && strcmp(action->valuestring, "on") == 0) {
        on = true;
    } else if (cJSON_IsString(action) && strcmp(action->valuestring, "off") == 0) {
        on = false;
    } else {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "action must be on or off");
    }
    cJSON_Delete(root);

    if (!wifi_mgr_is_connected()) {
        return send_error(req, "503 Service Unavailable", "wifi disconnected");
    }
    if (nas_ctl_request_fnconnect(on) != ESP_OK) {
        return send_error(req, "409 Conflict", "action already in progress");
    }

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "message", "fnconnect action queued");
    return send_json(req, resp, "202 Accepted");
}

static esp_err_t override_post_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        return send_error(req, "401 Unauthorized", "unauthorized");
    }
    char body[256];
    if (req->content_len == 0 || req->content_len >= sizeof(body)) {
        return send_error(req, "400 Bad Request", "invalid body");
    }
    if (read_body(req, body, sizeof(body)) != ESP_OK) {
        return send_error(req, "400 Bad Request", "body receive failed");
    }

    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "invalid json");
    }
    cJSON *j_action = cJSON_GetObjectItemCaseSensitive(root, "action");
    cJSON *j_hours = cJSON_GetObjectItemCaseSensitive(root, "hours");
    char action[32] = "";
    int hours = 0;
    bool has_hours = false;
    if (cJSON_IsString(j_action) && j_action->valuestring != NULL) {
        snprintf(action, sizeof(action), "%s", j_action->valuestring);
    }
    if (cJSON_IsNumber(j_hours)) {
        hours = j_hours->valueint;
        has_hours = true;
    }
    cJSON_Delete(root);

    esp_err_t err;
    if (strcmp(action, "skip_next_off") == 0) {
        err = nas_ctl_set_skip_next_off(true);
    } else if (strcmp(action, "clear_skip_next_off") == 0) {
        err = nas_ctl_set_skip_next_off(false);
    } else if (strcmp(action, "pause") == 0) {
        err = nas_ctl_set_schedule_paused(true);
    } else if (strcmp(action, "resume") == 0) {
        err = nas_ctl_set_schedule_paused(false);
    } else if (strcmp(action, "hold_on") == 0) {
        if (!has_hours || hours < 1 || hours > 168) {
            return send_error(req, "400 Bad Request", "hours must be 1..168");
        }
        if (!time_sync_is_valid()) {
            return send_error(req, "503 Service Unavailable", "time not synced");
        }
        err = nas_ctl_set_hold_on_seconds((uint32_t)hours * 3600u);
    } else if (strcmp(action, "clear_hold_on") == 0) {
        err = nas_ctl_set_hold_on_seconds(0);
    } else {
        return send_error(req, "400 Bad Request", "unknown override action");
    }

    if (err == ESP_ERR_INVALID_STATE) {
        return send_error(req, "409 Conflict", "action already in progress");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "failed to save override");
    }

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "message", "override updated");
    return send_json(req, resp, NULL);
}

static esp_err_t reboot_post_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        return send_error(req, "401 Unauthorized", "unauthorized");
    }
    event_log_add("收到手动重启请求");
    schedule_restart(1500);
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "message", "rebooting");
    return send_json(req, resp, NULL);
}

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    if (!token_ok(req)) {
        return send_error(req, "401 Unauthorized", "unauthorized");
    }
    if (nas_ctl_is_busy()) {
        return send_error(req, "409 Conflict", "power action in progress");
    }
    if (req->content_len == 0) {
        return send_error(req, "400 Bad Request", "empty body");
    }

    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (update == NULL) {
        return send_error(req, "500 Internal Server Error", "no OTA partition");
    }
    if (req->content_len > update->size) {
        return send_error(req, "413 Payload Too Large", "firmware too large");
    }

    esp_ota_handle_t handle = 0;
    bool handle_active = false;
    esp_err_t err = esp_ota_begin(update, req->content_len, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        event_log_add("固件升级启动失败：%s", esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error", "OTA begin failed");
    }
    handle_active = true;
    event_log_add("开始上传固件（%u 字节）", (unsigned)req->content_len);

    char *buf = malloc(OTA_CHUNK_SIZE);
    if (buf == NULL) {
        err = ESP_ERR_NO_MEM;
    } else {
        size_t remaining = req->content_len;
        int timeouts = 0;
        while (remaining > 0 && err == ESP_OK) {
            size_t want = remaining > OTA_CHUNK_SIZE ? OTA_CHUNK_SIZE : remaining;
            int ret = httpd_req_recv(req, buf, want);
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++timeouts > 5) {
                    err = ESP_ERR_TIMEOUT;
                    break;
                }
                continue;
            }
            if (ret <= 0) {
                err = ESP_FAIL;
                break;
            }
            err = esp_ota_write(handle, buf, (size_t)ret);
            if (err == ESP_OK) {
                remaining -= (size_t)ret;
                timeouts = 0;
            }
        }
        free(buf);
    }

    if (err == ESP_OK) {
        err = esp_ota_end(handle);
        handle_active = false;
    }
    if (err != ESP_OK) {
        if (handle_active) {
            esp_ota_abort(handle);
        }
        ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
        event_log_add("固件升级失败：%s", esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error", "OTA failed");
    }

    err = esp_ota_set_boot_partition(update);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        event_log_add("设置启动分区失败：%s", esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error", "OTA boot partition failed");
    }

    ESP_LOGI(TAG, "OTA success, next boot partition: %s", update->label);
    event_log_add("固件升级成功，即将重启进入 %s", update->label);
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "partition", update->label);
    cJSON_AddStringToObject(resp, "message", "OTA successful, rebooting");
    schedule_restart(2000);
    return send_json(req, resp, NULL);
}

static const httpd_uri_t s_uris[] = {
    { .uri = "/",              .method = HTTP_GET,  .handler = root_get_handler },
    { .uri = "/api/status",    .method = HTTP_GET,  .handler = status_get_handler },
    { .uri = "/api/schedule",  .method = HTTP_GET,  .handler = schedule_get_handler },
    { .uri = "/api/schedule",  .method = HTTP_POST, .handler = schedule_post_handler },
    { .uri = "/api/power",     .method = HTTP_POST, .handler = power_post_handler },
    { .uri = "/api/fnconnect", .method = HTTP_POST, .handler = fnconnect_post_handler },
    { .uri = "/api/override",  .method = HTTP_POST, .handler = override_post_handler },
    { .uri = "/api/ota",       .method = HTTP_POST, .handler = ota_post_handler },
    { .uri = "/api/reboot",    .method = HTTP_POST, .handler = reboot_post_handler },
};

esp_err_t web_server_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 10240;
    config.max_open_sockets = 7;
    config.max_uri_handlers = 12;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    config.server_port = WEB_SERVER_PORT;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    for (size_t i = 0; i < sizeof(s_uris) / sizeof(s_uris[0]); i++) {
        err = httpd_register_uri_handler(s_server, &s_uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", s_uris[i].uri, esp_err_to_name(err));
        }
    }

    s_started = true;
    ESP_LOGI(TAG, "HTTP server started (port %d)", WEB_SERVER_PORT);
    return ESP_OK;
}

void web_server_tick(void)
{
    int64_t restart_at;
    taskENTER_CRITICAL(&s_web_lock);
    restart_at = s_restart_at_ms;
    taskEXIT_CRITICAL(&s_web_lock);
    if (restart_at != 0 && now_ms() >= restart_at) {
        taskENTER_CRITICAL(&s_web_lock);
        s_restart_at_ms = 0;
        taskEXIT_CRITICAL(&s_web_lock);
        ESP_LOGI(TAG, "restarting now");
        esp_restart();
    }
}
