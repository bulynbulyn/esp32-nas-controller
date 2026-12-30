#include "nas_ctl.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "libssh2.h"
#include "libssh2_config.h"

#include "lwip/sockets.h"

#include "app_config.h"
#include "event_log.h"
#include "time_sync.h"
#include "wifi_mgr.h"

#define TAG "nasctl"

#define SCHEDULE_NVS_NAMESPACE "nasctl"
#define SCHEDULE_NVS_KEY       "rules"
#define SCHEDULE_BLOB_MAGIC    0x4E415352u  /* "NASR" */
#define SCHEDULE_BLOB_VERSION  1
#define OVERRIDE_NVS_KEY       "overrides"
#define OVERRIDE_BLOB_MAGIC    0x4E41534Fu  /* "NASO" */
#define OVERRIDE_BLOB_VERSION  1
#define OVERRIDE_FLAG_SKIP_NEXT_OFF 0x0001u
#define OVERRIDE_FLAG_PAUSED        0x0002u

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t count;
    nas_schedule_rule_t rules[NAS_MAX_RULES];
} schedule_blob_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    int64_t hold_on_until;
} override_blob_t;

typedef struct {
    bool skip_next_off;
    bool schedule_paused;
    int64_t hold_on_until;
} schedule_override_t;

extern const uint8_t esp32_nas_rsa_start[] asm("_binary_esp32_nas_rsa_start");
extern const uint8_t esp32_nas_rsa_pub_start[] asm("_binary_esp32_nas_rsa_pub_start");

typedef enum {
    ACTION_IDLE = 0,
    ACTION_WAIT_ON,
    ACTION_WAIT_OFF,
    ACTION_OFF_DELAY,
    ACTION_FN_WAIT_ON,
    ACTION_FN_RUN,
} action_state_t;

typedef enum {
    MANUAL_NONE = 0,
    MANUAL_POWER_ON,
    MANUAL_POWER_OFF,
    MANUAL_FN_ON,
    MANUAL_FN_OFF,
} manual_action_t;

static const nas_schedule_rule_t s_default_rules[] = NAS_SCHEDULE_RULES;
static nas_schedule_rule_t s_rules[NAS_MAX_RULES];
static size_t s_rule_count;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_rules_changed;
static volatile manual_action_t s_manual_action;

static const uint8_t s_allowed_hostkeys[][32] = {
    NAS_HOSTKEY_SHA256_ED25519,
    NAS_HOSTKEY_SHA256_ECDSA,
    NAS_HOSTKEY_SHA256_RSA,
};
static const uint8_t s_nas_mac[6] = NAS_MAC_BYTES;

static bool s_ssh_ready;
static action_state_t s_action = ACTION_IDLE;
static int64_t s_action_deadline_ms;
static int64_t s_next_attempt_ms;
static int64_t s_next_probe_ms;
static int s_action_attempts;
static bool s_online;
static int s_offline_streak;
static bool s_desired_valid;
static bool s_desired;
static int64_t s_next_status_log_ms;
static bool s_fn_enable;
static schedule_override_t s_override;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ---------------- persistent schedule ---------------- */

static bool rules_valid(const nas_schedule_rule_t *rules, size_t count)
{
    if (rules == NULL || count == 0 || count > NAS_MAX_RULES) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        const nas_schedule_rule_t *rule = &rules[i];
        if (rule->days == 0 || (rule->days & ~0x7Fu) != 0) {
            return false;
        }
        if (rule->hour >= 24 || rule->minute >= 60) {
            return false;
        }
        if (rule->action != NAS_ACTION_ON && rule->action != NAS_ACTION_OFF) {
            return false;
        }
    }
    return true;
}

static esp_err_t rules_save_nvs(const nas_schedule_rule_t *rules, size_t count)
{
    schedule_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.magic = SCHEDULE_BLOB_MAGIC;
    blob.version = SCHEDULE_BLOB_VERSION;
    blob.count = (uint16_t)count;
    memcpy(blob.rules, rules, count * sizeof(blob.rules[0]));

    nvs_handle_t handle;
    esp_err_t err = nvs_open(SCHEDULE_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, SCHEDULE_NVS_KEY, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static void rules_load_nvs(void)
{
    bool loaded = false;
    nvs_handle_t handle;
    if (nvs_open(SCHEDULE_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        schedule_blob_t blob;
        size_t len = sizeof(blob);
        if (nvs_get_blob(handle, SCHEDULE_NVS_KEY, &blob, &len) == ESP_OK &&
            len == sizeof(blob) &&
            blob.magic == SCHEDULE_BLOB_MAGIC &&
            blob.version == SCHEDULE_BLOB_VERSION &&
            blob.count <= NAS_MAX_RULES &&
            rules_valid(blob.rules, blob.count)) {
            memcpy(s_rules, blob.rules, blob.count * sizeof(s_rules[0]));
            s_rule_count = blob.count;
            loaded = true;
        }
        nvs_close(handle);
    }

    if (!loaded) {
        size_t count = sizeof(s_default_rules) / sizeof(s_default_rules[0]);
        if (count > NAS_MAX_RULES) {
            count = NAS_MAX_RULES;
        }
        memcpy(s_rules, s_default_rules, count * sizeof(s_rules[0]));
        s_rule_count = count;
        ESP_LOGI(TAG, "using default schedule (%u rules)", (unsigned)count);
    } else {
        ESP_LOGI(TAG, "loaded schedule from NVS (%u rules)", (unsigned)s_rule_count);
    }
}

/* ---------------- persistent schedule overrides ---------------- */

static void override_snapshot(schedule_override_t *out)
{
    taskENTER_CRITICAL(&s_state_lock);
    *out = s_override;
    taskEXIT_CRITICAL(&s_state_lock);
}

static void override_store_ram(const schedule_override_t *ov)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_override = *ov;
    taskEXIT_CRITICAL(&s_state_lock);
}

static esp_err_t override_save_nvs(const schedule_override_t *ov)
{
    override_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.magic = OVERRIDE_BLOB_MAGIC;
    blob.version = OVERRIDE_BLOB_VERSION;
    if (ov->skip_next_off) {
        blob.flags |= OVERRIDE_FLAG_SKIP_NEXT_OFF;
    }
    if (ov->schedule_paused) {
        blob.flags |= OVERRIDE_FLAG_PAUSED;
    }
    blob.hold_on_until = ov->hold_on_until;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(SCHEDULE_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, OVERRIDE_NVS_KEY, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static esp_err_t override_apply(const schedule_override_t *next)
{
    esp_err_t err = override_save_nvs(next);
    if (err != ESP_OK) {
        return err;
    }
    override_store_ram(next);
    return ESP_OK;
}

static void overrides_load_nvs(void)
{
    schedule_override_t ov;
    memset(&ov, 0, sizeof(ov));

    nvs_handle_t handle;
    if (nvs_open(SCHEDULE_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        override_blob_t blob;
        size_t len = sizeof(blob);
        if (nvs_get_blob(handle, OVERRIDE_NVS_KEY, &blob, &len) == ESP_OK &&
            len == sizeof(blob) &&
            blob.magic == OVERRIDE_BLOB_MAGIC &&
            blob.version == OVERRIDE_BLOB_VERSION) {
            ov.skip_next_off = (blob.flags & OVERRIDE_FLAG_SKIP_NEXT_OFF) != 0;
            ov.schedule_paused = (blob.flags & OVERRIDE_FLAG_PAUSED) != 0;
            ov.hold_on_until = blob.hold_on_until;
            if (ov.hold_on_until < 0) {
                ov.hold_on_until = 0;
            }
        }
        nvs_close(handle);
    }
    override_store_ram(&ov);

    if (ov.skip_next_off || ov.schedule_paused || ov.hold_on_until > 0) {
        ESP_LOGI(TAG, "loaded schedule overrides: paused=%d skip=%d hold=%d",
                 ov.schedule_paused, ov.skip_next_off, ov.hold_on_until > 0);
    }
}

/* ---------------- schedule ---------------- */

/*
 * Find the most recent scheduled rule occurrence at or before now. That
 * occurrence's action defines the desired power state at this moment; this is
 * what lets the device reconcile after a boot/power outage.
 *
 * Scans up to 7 days back to support weekly day masks.
 */
static bool schedule_latest_desired(bool *desired_out)
{
    nas_schedule_rule_t rules[NAS_MAX_RULES];
    taskENTER_CRITICAL(&s_state_lock);
    size_t rule_count = s_rule_count;
    if (rule_count > NAS_MAX_RULES) {
        rule_count = NAS_MAX_RULES;
    }
    memcpy(rules, s_rules, rule_count * sizeof(rules[0]));
    taskEXIT_CRITICAL(&s_state_lock);

    if (rule_count == 0) {
        return false;
    }

    time_t now = time(NULL);
    struct tm tm_now;
    if (localtime_r(&now, &tm_now) == NULL) {
        return false;
    }

    bool found = false;
    time_t best_time = 0;
    bool best_action = false;

    for (size_t i = 0; i < rule_count; i++) {
        const nas_schedule_rule_t *rule = &rules[i];
        for (int back = 0; back <= 7; back++) {
            struct tm cand = tm_now;
            cand.tm_hour = rule->hour;
            cand.tm_min = rule->minute;
            cand.tm_sec = 0;
            cand.tm_isdst = -1;
            cand.tm_mday -= back;

            time_t t = mktime(&cand);
            if (t == (time_t)-1 || t > now) {
                continue;
            }
            if ((rule->days & (uint8_t)(1u << cand.tm_wday)) == 0) {
                continue;
            }
            if (!found || t > best_time) {
                found = true;
                best_time = t;
                best_action = (rule->action == NAS_ACTION_ON);
            }
        }
    }

    if (!found) {
        return false;
    }
    *desired_out = best_action;
    return true;
}

bool nas_ctl_get_next_action(nas_next_action_t *out)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (!time_sync_is_valid()) {
        return false;
    }

    time_t now = time(NULL);
    if (now <= 0) {
        return false;
    }

    nas_schedule_rule_t rules[NAS_MAX_RULES];
    taskENTER_CRITICAL(&s_state_lock);
    size_t rule_count = s_rule_count;
    if (rule_count > NAS_MAX_RULES) {
        rule_count = NAS_MAX_RULES;
    }
    memcpy(rules, s_rules, rule_count * sizeof(rules[0]));
    taskEXIT_CRITICAL(&s_state_lock);
    if (rule_count == 0) {
        return false;
    }

    struct tm tm_now;
    if (localtime_r(&now, &tm_now) == NULL) {
        return false;
    }

    bool found = false;
    time_t best_time = 0;
    bool best_action = false;
    for (size_t i = 0; i < rule_count; i++) {
        const nas_schedule_rule_t *rule = &rules[i];
        for (int ahead = 0; ahead <= 7; ahead++) {
            struct tm cand = tm_now;
            cand.tm_hour = rule->hour;
            cand.tm_min = rule->minute;
            cand.tm_sec = 0;
            cand.tm_isdst = -1;
            cand.tm_mday += ahead;

            time_t t = mktime(&cand);
            if (t == (time_t)-1 || t <= now) {
                continue;
            }
            if ((rule->days & (uint8_t)(1u << cand.tm_wday)) == 0) {
                continue;
            }
            if (!found || t < best_time) {
                found = true;
                best_time = t;
                best_action = (rule->action == NAS_ACTION_ON);
            }
        }
    }
    if (!found) {
        return false;
    }

    out->valid = true;
    out->power_on = best_action;
    out->when = (int64_t)best_time;
    out->in_seconds = (int64_t)(best_time - now);
    return true;
}

void nas_ctl_get_overrides(nas_override_state_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));

    schedule_override_t ov;
    override_snapshot(&ov);
    out->skip_next_off = ov.skip_next_off;
    out->schedule_paused = ov.schedule_paused;

    if (time_sync_is_valid()) {
        int64_t now = (int64_t)time(NULL);
        if (ov.hold_on_until > now) {
            out->hold_on_active = true;
            out->hold_on_until = ov.hold_on_until;
            out->hold_on_remaining_s = ov.hold_on_until - now;
        }
    }
}

esp_err_t nas_ctl_set_skip_next_off(bool enabled)
{
    if (nas_ctl_is_busy()) {
        return ESP_ERR_INVALID_STATE;
    }
    schedule_override_t ov;
    override_snapshot(&ov);
    if (ov.skip_next_off == enabled) {
        return ESP_OK;
    }
    ov.skip_next_off = enabled;
    esp_err_t err = override_apply(&ov);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to save skip override: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "skip next power-off override: %s", enabled ? "on" : "off");
    event_log_add("%s", enabled ? "已设置跳过下一次定时关机" : "已取消跳过下一次定时关机");
    return ESP_OK;
}

esp_err_t nas_ctl_set_schedule_paused(bool paused)
{
    if (nas_ctl_is_busy()) {
        return ESP_ERR_INVALID_STATE;
    }
    schedule_override_t ov;
    override_snapshot(&ov);
    if (ov.schedule_paused == paused) {
        return ESP_OK;
    }
    ov.schedule_paused = paused;
    esp_err_t err = override_apply(&ov);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to save pause override: %s", esp_err_to_name(err));
        return err;
    }
    if (!paused) {
        s_desired_valid = false;
    }
    ESP_LOGI(TAG, "schedule paused override: %s", paused ? "on" : "off");
    event_log_add("%s", paused ? "自动日程已暂停" : "自动日程已恢复");
    return ESP_OK;
}

esp_err_t nas_ctl_set_hold_on_seconds(uint32_t seconds)
{
    if (nas_ctl_is_busy()) {
        return ESP_ERR_INVALID_STATE;
    }

    int64_t until = 0;
    if (seconds > 0) {
        if (!time_sync_is_valid()) {
            return ESP_ERR_INVALID_STATE;
        }
        time_t now = time(NULL);
        if (now <= 0) {
            return ESP_ERR_INVALID_STATE;
        }
        until = (int64_t)now + (int64_t)seconds;
    }

    schedule_override_t ov;
    override_snapshot(&ov);
    if (ov.hold_on_until == until) {
        return ESP_OK;
    }
    ov.hold_on_until = until;
    esp_err_t err = override_apply(&ov);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to save hold-on override: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "hold-on override: %lld", (long long)until);
    if (seconds > 0) {
        unsigned hours = (unsigned)((seconds + 3599u) / 3600u);
        event_log_add("已设置保持开机（%u 小时）", hours);
    } else {
        event_log_add("已取消保持开机");
    }
    return ESP_OK;
}

bool nas_ctl_manual_off_pending(int64_t *remaining_s)
{
    bool pending = (s_action == ACTION_OFF_DELAY);
    int64_t remaining = 0;
    if (pending) {
        int64_t left_ms = s_action_deadline_ms - now_ms();
        if (left_ms < 0) {
            left_ms = 0;
        }
        remaining = (left_ms + 999) / 1000;
    }
    if (remaining_s != NULL) {
        *remaining_s = remaining;
    }
    return pending;
}

esp_err_t nas_ctl_cancel_manual_off(void)
{
    bool cancelled = false;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_action == ACTION_OFF_DELAY) {
        s_action = ACTION_IDLE;
        cancelled = true;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    if (!cancelled) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Manual power-off cancelled");
    event_log_add("已取消手动关机");
    return ESP_OK;
}

/* ---------------- TCP helpers ---------------- */

/* Connect with a bounded timeout; returns a blocking socket or -1. */
static int tcp_connect_timeout(const char *ip, uint16_t port, int timeout_ms)
{
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr(ip);

    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(sock);
        return -1;
    }

    int rc = connect(sock, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(sock);
        return -1;
    }

    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        rc = select(sock + 1, NULL, &wfds, NULL, &tv);
        if (rc <= 0) {
            close(sock);
            return -1;
        }
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &len) < 0 ||
            so_error != 0) {
            close(sock);
            return -1;
        }
    }

    if (fcntl(sock, F_SETFL, flags) < 0) {
        close(sock);
        return -1;
    }
    return sock;
}

static bool probe_nas_once(void)
{
    int sock = tcp_connect_timeout(NAS_IP_ADDR, NAS_SSH_PORT, NAS_PROBE_TIMEOUT_MS);
    if (sock < 0) {
        return false;
    }
    close(sock);
    return true;
}

static void update_online_state(void)
{
    if (!wifi_mgr_is_connected()) {
        return;
    }

    if (probe_nas_once()) {
        s_offline_streak = 0;
        if (!s_online) {
            ESP_LOGI(TAG, "NAS is ONLINE (SSH port reachable)");
            event_log_add("NAS 已上线");
        }
        s_online = true;
    } else if (s_online) {
        s_offline_streak++;
        if (s_offline_streak >= NAS_OFFLINE_CONFIRM_COUNT) {
            s_online = false;
            s_offline_streak = 0;
            ESP_LOGI(TAG, "NAS is OFFLINE");
            event_log_add("NAS 已离线");
        }
    } else {
        s_offline_streak = 0;
    }
}

/*
 * Fresh two-probe check used right before starting a schedule action, so a
 * stale s_online value cannot make us skip a needed power-on/power-off.
 * Treats the NAS as online if either probe succeeds.
 */
static bool probe_online_now(void)
{
    bool online = probe_nas_once();
    if (!online) {
        vTaskDelay(pdMS_TO_TICKS(150));
        online = probe_nas_once();
    }
    if (online != s_online) {
        ESP_LOGI(TAG, "NAS state (immediate probe): %s",
                 online ? "ONLINE" : "OFFLINE");
    }
    s_online = online;
    s_offline_streak = 0;
    return online;
}

/* ---------------- WOL ---------------- */

static void send_wol_packets(void)
{
    uint8_t packet[102];
    memset(packet, 0xFF, 6);
    for (int i = 0; i < 16; i++) {
        memcpy(packet + 6 + i * 6, s_nas_mac, 6);
    }

    const char *targets[] = { NAS_SUBNET_BROADCAST, "255.255.255.255" };
    for (size_t t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
        int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) {
            ESP_LOGW(TAG, "WOL socket failed (errno=%d)", errno);
            continue;
        }
        int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));

        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(9);
        dst.sin_addr.s_addr = inet_addr(targets[t]);

        for (int i = 0; i < 3; i++) {
            if (sendto(sock, packet, sizeof(packet), 0,
                       (struct sockaddr *)&dst, sizeof(dst)) < 0) {
                ESP_LOGW(TAG, "WOL send to %s failed (errno=%d)", targets[t], errno);
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        close(sock);
    }
    ESP_LOGI(TAG, "WOL magic packet sent");
}

/* ---------------- SSH shutdown ---------------- */

static bool hostkey_allowed(const uint8_t *hash)
{
    for (size_t i = 0; i < sizeof(s_allowed_hostkeys) / sizeof(s_allowed_hostkeys[0]); i++) {
        if (memcmp(hash, s_allowed_hostkeys[i], 32) == 0) {
            return true;
        }
    }
    return false;
}

static void log_ssh_error(LIBSSH2_SESSION *session, const char *what, int rc)
{
    char *msg = NULL;
    int msg_len = 0;
    if (session != NULL) {
        libssh2_session_last_error(session, &msg, &msg_len, 0);
    }
    if (msg != NULL && msg_len > 0) {
        ESP_LOGE(TAG, "%s失败（rc=%d）：%.*s", what, rc, msg_len, msg);
    } else {
        ESP_LOGE(TAG, "%s失败（rc=%d）", what, rc);
    }
    event_log_add("%s失败（rc=%d）", what, rc);
}

typedef struct {
    int sock;
    LIBSSH2_SESSION *session;
    bool session_ready;
} ssh_conn_t;

static void ssh_connection_close(ssh_conn_t *conn, LIBSSH2_CHANNEL *channel)
{
    if (conn->session != NULL) {
        libssh2_session_set_timeout(conn->session, 3000);
        if (channel != NULL) {
            libssh2_channel_free(channel);
        }
        if (conn->session_ready) {
            libssh2_session_disconnect(conn->session, "bye");
        }
        libssh2_session_free(conn->session);
        conn->session = NULL;
        conn->session_ready = false;
    }
    if (conn->sock >= 0) {
        close(conn->sock);
        conn->sock = -1;
    }
}

static int ssh_connect_and_auth(ssh_conn_t *conn, const char *user)
{
    memset(conn, 0, sizeof(*conn));
    conn->sock = -1;

    if (!s_ssh_ready) {
        ESP_LOGE(TAG, "libssh2 is not initialized");
        return -1;
    }

    conn->sock = tcp_connect_timeout(NAS_IP_ADDR, NAS_SSH_PORT, NAS_SSH_CONNECT_TIMEOUT_MS);
    if (conn->sock < 0) {
        ESP_LOGW(TAG, "SSH connect to %s:%d failed", NAS_IP_ADDR, NAS_SSH_PORT);
        return -1;
    }

    conn->session = libssh2_session_init();
    if (conn->session == NULL) {
        ESP_LOGE(TAG, "libssh2_session_init failed");
        ssh_connection_close(conn, NULL);
        return -1;
    }
    libssh2_session_set_blocking(conn->session, 1);
    libssh2_session_set_timeout(conn->session, NAS_SSH_IO_TIMEOUT_MS);

    int rc = libssh2_session_handshake(conn->session, conn->sock);
    if (rc != 0) {
        log_ssh_error(conn->session, "SSH 握手", rc);
        ssh_connection_close(conn, NULL);
        return -1;
    }
    conn->session_ready = true;

    size_t hostkey_len = 0;
    int hostkey_type = 0;
    const char *hostkey = libssh2_session_hostkey(conn->session, &hostkey_len, &hostkey_type);
    const char *hash = libssh2_hostkey_hash(conn->session, LIBSSH2_HOSTKEY_HASH_SHA256);
    if (hostkey == NULL || hash == NULL ||
        !hostkey_allowed((const uint8_t *)hash)) {
        ESP_LOGE(TAG, "SSH host key verification FAILED (type=%d)", hostkey_type);
        event_log_add("SSH 主机密钥校验失败");
        ssh_connection_close(conn, NULL);
        return -1;
    }
    ESP_LOGI(TAG, "SSH host key verified (type=%d)", hostkey_type);
    event_log_add("SSH 主机密钥校验通过（类型 %d）", hostkey_type);

    const char *privkey = (const char *)esp32_nas_rsa_start;
    const char *pubkey = (const char *)esp32_nas_rsa_pub_start;
    rc = libssh2_userauth_publickey_frommemory(
        conn->session,
        user, strlen(user),
        pubkey, strlen(pubkey),
        privkey, strlen(privkey),
        NULL);
    if (rc != 0) {
        log_ssh_error(conn->session, "SSH 公钥认证", rc);
        ssh_connection_close(conn, NULL);
        return -1;
    }
    ESP_LOGI(TAG, "SSH auth OK");
    event_log_add("SSH 登录认证成功");
    return 0;
}

static int ssh_shutdown_nas(void)
{
    ssh_conn_t conn;
    LIBSSH2_CHANNEL *channel = NULL;
    int rc = -1;

    if (ssh_connect_and_auth(&conn, NAS_SSH_USER) != 0) {
        return -1;
    }

    channel = libssh2_channel_open_session(conn.session);
    if (channel == NULL) {
        log_ssh_error(conn.session, "SSH 打开会话通道", -1);
        goto cleanup;
    }

    /*
     * The NAS authorized_keys entry forces
     * "sudo -n /usr/sbin/poweroff"; OpenSSH ignores this command string.
     */
    rc = libssh2_channel_exec(channel, "poweroff");
    if (rc != 0) {
        log_ssh_error(conn.session, "SSH 执行关机命令", rc);
        goto cleanup;
    }

    /* Give the forced command a chance to run and the server to drop us. */
    int64_t start = now_ms();
    while (now_ms() - start < 5000) {
        char buf[64];
        ssize_t n = libssh2_channel_read(channel, buf, sizeof(buf));
        if (n > 0) {
            ESP_LOGI(TAG, "SSH output: %.*s", (int)n, buf);
            continue;
        }
        if (n == 0) {
            break;
        }
        if (n == LIBSSH2_ERROR_EAGAIN) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        /* The NAS is going down and closed the connection. */
        break;
    }
    ESP_LOGI(TAG, "SSH shutdown request sent");
    event_log_add("SSH 关机指令已发送");
    rc = 0;

cleanup:
    ssh_connection_close(&conn, channel);
    return rc;
}

static int ssh_fnconnect_command(bool enable)
{
    const char *command = enable ? "fnconnect-on" : "fnconnect-off";
    ssh_conn_t conn;
    LIBSSH2_CHANNEL *channel = NULL;
    char output[192];
    size_t output_len = 0;
    int rc = -1;

    output[0] = '\0';

    if (ssh_connect_and_auth(&conn, NAS_FN_SSH_USER) != 0) {
        return -1;
    }

    channel = libssh2_channel_open_session(conn.session);
    if (channel == NULL) {
        log_ssh_error(conn.session, "SSH 打开 FN Connect 会话通道", -1);
        goto cleanup;
    }

    rc = libssh2_channel_exec(channel, command);
    if (rc != 0) {
        log_ssh_error(conn.session, "SSH 执行 FN Connect 命令", rc);
        goto cleanup;
    }

    for (;;) {
        char buf[64];
        ssize_t n = libssh2_channel_read(channel, buf, sizeof(buf));
        if (n > 0) {
            size_t room = sizeof(output) - 1 - output_len;
            size_t copy = (size_t)n < room ? (size_t)n : room;
            if (copy > 0) {
                memcpy(output + output_len, buf, copy);
                output_len += copy;
                output[output_len] = '\0';
            }
            continue;
        }
        if (n == 0) {
            break;
        }
        if (n == LIBSSH2_ERROR_EAGAIN) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        log_ssh_error(conn.session, "SSH 读取 FN Connect 输出", (int)n);
        goto cleanup;
    }

    while (output_len > 0 &&
           (output[output_len - 1] == '\n' || output[output_len - 1] == '\r')) {
        output[--output_len] = '\0';
    }

    rc = libssh2_channel_close(channel);
    if (rc != 0) {
        log_ssh_error(conn.session, "SSH 关闭 FN Connect 通道", rc);
        goto cleanup;
    }

    int exit_code = libssh2_channel_get_exit_status(channel);
    if (exit_code != 0) {
        ESP_LOGE(TAG, "FN Connect SSH command failed (exit=%d): %s",
                 exit_code, output);
        event_log_add("FN Connect %s失败（exit=%d）%s",
                      enable ? "开启" : "关闭", exit_code, output);
        rc = -1;
        goto cleanup;
    }

    ESP_LOGI(TAG, "FN Connect SSH command ok: %s", output);
    event_log_add("FN Connect %s成功：%s", enable ? "开启" : "关闭",
                  output_len > 0 ? output : "ok");
    rc = 0;

cleanup:
    ssh_connection_close(&conn, channel);
    return rc;
}

/* ---------------- action state machine ---------------- */

static void start_action(bool want_on)
{
    /* Called only while Wi-Fi is connected, so this probe is meaningful. */
    bool actual_online = probe_online_now();

    if (want_on == actual_online) {
        s_action = ACTION_IDLE;
        ESP_LOGI(TAG, "Desired state %s already satisfied (NAS %s)",
                 want_on ? "ON" : "OFF", actual_online ? "online" : "offline");
        event_log_add("目标已是%s（NAS %s）", want_on ? "开机" : "关机",
                      actual_online ? "在线" : "离线");
        return;
    }

    s_action_attempts = 0;
    s_next_attempt_ms = 0;
    if (want_on) {
        s_action = ACTION_WAIT_ON;
        s_action_deadline_ms = now_ms() + NAS_ACTION_ON_TIMEOUT_MS;
        ESP_LOGI(TAG, "Power-ON action started");
        event_log_add("开始执行开机");
    } else {
        s_action = ACTION_WAIT_OFF;
        s_action_deadline_ms = now_ms() + NAS_ACTION_OFF_TIMEOUT_MS;
        ESP_LOGI(TAG, "Power-OFF action started");
        event_log_add("开始执行关机");
    }
}

static void start_manual_power_off(void)
{
    bool actual_online = probe_online_now();
    if (!actual_online) {
        s_action = ACTION_IDLE;
        ESP_LOGI(TAG, "Manual power-OFF requested while NAS is offline");
        event_log_add("目标已是关机（NAS 离线）");
        return;
    }

    s_action = ACTION_OFF_DELAY;
    s_action_deadline_ms = now_ms() + NAS_MANUAL_OFF_DELAY_MS;
    s_action_attempts = 0;
    s_next_attempt_ms = 0;
    ESP_LOGI(TAG, "Manual power-off countdown started (%d s)",
             (int)(NAS_MANUAL_OFF_DELAY_MS / 1000));
    event_log_add("手动关机倒计时开始（%u 秒，可取消）",
                  (unsigned)(NAS_MANUAL_OFF_DELAY_MS / 1000));
}

static void start_fnconnect(bool enable)
{
    /* Called only while Wi-Fi is connected, so this probe is meaningful. */
    bool actual_online = probe_online_now();

    s_fn_enable = enable;
    s_action_attempts = 0;
    s_next_attempt_ms = 0;

    if (!enable) {
        if (!actual_online) {
            s_action = ACTION_IDLE;
            ESP_LOGI(TAG, "NAS is offline; FN Connect is already unavailable");
            event_log_add("NAS 离线，无需关闭 FN Connect");
            return;
        }
        s_action = ACTION_FN_RUN;
        s_action_deadline_ms = now_ms() + NAS_FNCONNECT_TIMEOUT_MS;
        ESP_LOGI(TAG, "FN Connect disable action started");
        event_log_add("开始关闭 FN Connect");
        return;
    }

    if (actual_online) {
        s_action = ACTION_FN_RUN;
        s_action_deadline_ms = now_ms() + NAS_FNCONNECT_TIMEOUT_MS;
        ESP_LOGI(TAG, "FN Connect enable action started");
        event_log_add("开始开启 FN Connect");
    } else {
        s_action = ACTION_FN_WAIT_ON;
        s_action_deadline_ms = now_ms() + NAS_ACTION_ON_TIMEOUT_MS;
        ESP_LOGI(TAG, "FN Connect enable action: waking NAS first");
        event_log_add("开始开启 FN Connect（先唤醒 NAS）");
    }
}

static void action_tick(int64_t now)
{
    if (s_action == ACTION_IDLE) {
        return;
    }
    if (s_action == ACTION_OFF_DELAY) {
        if (now < s_action_deadline_ms) {
            return;
        }
        ESP_LOGI(TAG, "Manual power-off countdown elapsed");
        event_log_add("手动关机倒计时结束");
        s_action = ACTION_IDLE;
        start_action(false);
        return;
    }
    if (now >= s_action_deadline_ms) {
        const char *label;
        switch (s_action) {
        case ACTION_WAIT_ON:
            label = "开机";
            break;
        case ACTION_WAIT_OFF:
            label = "关机";
            break;
        case ACTION_FN_WAIT_ON:
        case ACTION_FN_RUN:
            label = s_fn_enable ? "开启 FN Connect" : "关闭 FN Connect";
            break;
        default:
            label = "操作";
            break;
        }
        ESP_LOGE(TAG, "%s action timed out", label);
        event_log_add("%s超时", label);
        s_action = ACTION_IDLE;
        return;
    }

    if (s_action == ACTION_WAIT_ON) {
        if (s_online) {
            ESP_LOGI(TAG, "NAS is online; power-ON complete");
            event_log_add("开机完成，NAS 已上线");
            s_action = ACTION_IDLE;
            return;
        }
        if (now >= s_next_attempt_ms) {
            if (wifi_mgr_is_connected()) {
                send_wol_packets();
                s_action_attempts++;
            }
            s_next_attempt_ms = now + NAS_WOL_RETRY_INTERVAL_MS;
        }
    } else if (s_action == ACTION_WAIT_OFF) {
        if (!s_online) {
            ESP_LOGI(TAG, "NAS is offline; power-OFF complete");
            event_log_add("关机完成，NAS 已离线");
            s_action = ACTION_IDLE;
            return;
        }
        if (now >= s_next_attempt_ms) {
            if (wifi_mgr_is_connected()) {
                ESP_LOGI(TAG, "Requesting NAS shutdown over SSH (attempt %d)",
                         s_action_attempts + 1);
                ssh_shutdown_nas();
                s_action_attempts++;
            }
            s_next_attempt_ms = now + NAS_SSH_RETRY_INTERVAL_MS;
        }
    } else if (s_action == ACTION_FN_WAIT_ON) {
        if (s_online) {
            ESP_LOGI(TAG, "NAS is online; running FN Connect enable");
            s_action = ACTION_FN_RUN;
            s_action_deadline_ms = now + NAS_FNCONNECT_TIMEOUT_MS;
            s_action_attempts = 0;
            s_next_attempt_ms = 0;
            return;
        }
        if (now >= s_next_attempt_ms) {
            if (wifi_mgr_is_connected()) {
                send_wol_packets();
                s_action_attempts++;
            }
            s_next_attempt_ms = now + NAS_WOL_RETRY_INTERVAL_MS;
        }
    } else if (s_action == ACTION_FN_RUN) {
        if (!s_online) {
            if (s_fn_enable) {
                ESP_LOGW(TAG, "NAS went offline; waiting before enabling FN Connect");
                event_log_add("NAS 已离线，等待重新上线后开启 FN Connect");
                s_action = ACTION_FN_WAIT_ON;
                s_action_deadline_ms = now + NAS_ACTION_ON_TIMEOUT_MS;
                s_action_attempts = 0;
                s_next_attempt_ms = 0;
            } else {
                ESP_LOGI(TAG, "NAS offline; FN Connect disable complete");
                event_log_add("NAS 已离线，无需关闭 FN Connect");
                s_action = ACTION_IDLE;
            }
            return;
        }
        if (now >= s_next_attempt_ms) {
            if (wifi_mgr_is_connected()) {
                ESP_LOGI(TAG, "Requesting FN Connect %s over SSH (attempt %d)",
                         s_fn_enable ? "enable" : "disable", s_action_attempts + 1);
                if (ssh_fnconnect_command(s_fn_enable) == 0) {
                    ESP_LOGI(TAG, "FN Connect %s action complete",
                             s_fn_enable ? "enable" : "disable");
                    s_action = ACTION_IDLE;
                    return;
                }
                s_action_attempts++;
            }
            s_next_attempt_ms = now + NAS_SSH_RETRY_INTERVAL_MS;
        }
    }
}

static void log_status(void)
{
    time_t now = time(NULL);
    struct tm tm;
    char timebuf[32] = "?";
    if (localtime_r(&now, &tm) != NULL) {
        if (strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &tm) == 0) {
            snprintf(timebuf, sizeof(timebuf), "?");
        }
    }

    ESP_LOGI(TAG, "status: %s wifi=%s(%s) time_valid=%s nas=%s desired=%s action=%s",
             timebuf,
             wifi_mgr_is_connected() ? "up" : "down", wifi_mgr_ip_str(),
             time_sync_is_valid() ? "yes" : "no",
             s_online ? "online" : "offline",
             s_desired_valid ? (s_desired ? "ON" : "OFF") : "?",
             nas_ctl_action_str());
}

void nas_ctl_init(void)
{
    int rc = libssh2_init(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "libssh2_init failed (%d)", rc);
        s_ssh_ready = false;
    } else {
        s_ssh_ready = true;
    }
    rules_load_nvs();
    overrides_load_nvs();
    s_rules_changed = false;
    s_manual_action = MANUAL_NONE;
    s_fn_enable = true;
    s_action = ACTION_IDLE;
    s_next_probe_ms = 0;
    s_next_status_log_ms = now_ms() + NAS_STATUS_LOG_INTERVAL_MS;
}

void nas_ctl_tick(void)
{
    int64_t now = now_ms();
    bool wifi_up = wifi_mgr_is_connected();
    bool time_valid = time_sync_is_valid();

    /* A web/API manual request is handed to the controller task. */
    manual_action_t manual = MANUAL_NONE;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_manual_action != MANUAL_NONE) {
        manual = s_manual_action;
        s_manual_action = MANUAL_NONE;
    }
    taskEXIT_CRITICAL(&s_state_lock);

    if (manual != MANUAL_NONE && wifi_up) {
        if (s_action == ACTION_IDLE) {
            switch (manual) {
            case MANUAL_POWER_ON:
                event_log_add("收到手动开机请求");
                start_action(true);
                break;
            case MANUAL_POWER_OFF:
                event_log_add("收到手动关机请求");
                start_manual_power_off();
                break;
            case MANUAL_FN_ON:
                event_log_add("收到开启 FN Connect 请求");
                start_fnconnect(true);
                break;
            case MANUAL_FN_OFF:
                event_log_add("收到关闭 FN Connect 请求");
                start_fnconnect(false);
                break;
            default:
                break;
            }
        } else {
            event_log_add("手动操作被忽略（当前有动作在执行）");
        }
    }

    /*
     * Schedule changes are evaluated only while Wi-Fi is up. If an event occurs
     * during an outage, the current desired state is recomputed when Wi-Fi comes
     * back. A schedule saved from the web UI does not trigger an immediate
     * reconciliation; it takes effect from the next rule boundary.
     */
    if (wifi_up && time_valid) {
        schedule_override_t ov;
        override_snapshot(&ov);
        int64_t now_epoch = (int64_t)time(NULL);

        if (ov.hold_on_until > 0 && now_epoch >= ov.hold_on_until) {
            ov.hold_on_until = 0;
            esp_err_t err = override_save_nvs(&ov);
            override_store_ram(&ov);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "failed to persist expired hold-on: %s", esp_err_to_name(err));
            }
            ESP_LOGI(TAG, "hold-on period ended");
            event_log_add("保持开机已结束");
            if (!ov.schedule_paused) {
                s_desired_valid = false;
            }
        }

        if (!ov.schedule_paused) {
            bool hold_active = ov.hold_on_until > now_epoch;
            bool desired;
            if (schedule_latest_desired(&desired)) {
                if (!s_desired_valid) {
                    s_desired_valid = true;
                    s_desired = desired;
                    taskENTER_CRITICAL(&s_state_lock);
                    s_rules_changed = false;
                    taskEXIT_CRITICAL(&s_state_lock);
                    ESP_LOGI(TAG, "Schedule: desired state is %s (boot reconcile %s)",
                             desired ? "ON" : "OFF",
                             NAS_RECONCILE_ON_BOOT ? "enabled" : "disabled");
                    event_log_add("时间表目标：%s（启动校准：%s）",
                                  desired ? "开机" : "关机",
                                  NAS_RECONCILE_ON_BOOT ? "启用" : "禁用");
                    if (NAS_RECONCILE_ON_BOOT) {
                        if (!desired && hold_active) {
                            ESP_LOGI(TAG, "hold-on active; deferring scheduled power-off");
                            event_log_add("保持开机中，暂不执行关机校准");
                        } else {
                            start_action(desired);
                        }
                    }
                } else if (desired != s_desired) {
                    bool rules_changed;
                    taskENTER_CRITICAL(&s_state_lock);
                    rules_changed = s_rules_changed;
                    s_rules_changed = false;
                    taskEXIT_CRITICAL(&s_state_lock);
                    s_desired = desired;
                    if (rules_changed) {
                        ESP_LOGI(TAG, "Schedule updated; desired %s waits for next rule time",
                                 desired ? "ON" : "OFF");
                        event_log_add("时间表已更新，目标 %s 将在下一规则时刻生效",
                                      desired ? "开机" : "关机");
                    } else {
                        bool skipped_by_skip = false;
                        bool skipped_by_hold = false;
                        if (!desired) {
                            if (ov.skip_next_off) {
                                schedule_override_t next = ov;
                                next.skip_next_off = false;
                                esp_err_t err = override_save_nvs(&next);
                                override_store_ram(&next);
                                if (err != ESP_OK) {
                                    ESP_LOGW(TAG, "failed to persist consumed skip: %s",
                                             esp_err_to_name(err));
                                }
                                ov = next;
                                skipped_by_skip = true;
                            }
                            if (hold_active) {
                                skipped_by_hold = true;
                            }
                        }
                        if (skipped_by_skip && skipped_by_hold) {
                            ESP_LOGI(TAG, "Scheduled power-off skipped (hold-on active)");
                            event_log_add("已跳过本次定时关机（保持开机中）");
                        } else if (skipped_by_skip) {
                            ESP_LOGI(TAG, "Scheduled power-off skipped once");
                            event_log_add("已跳过本次定时关机");
                        } else if (skipped_by_hold) {
                            ESP_LOGI(TAG, "Scheduled power-off skipped (hold-on active)");
                            event_log_add("保持开机中，跳过本次定时关机");
                        } else {
                            ESP_LOGI(TAG, "Schedule transition: desired state -> %s",
                                     desired ? "ON" : "OFF");
                            event_log_add("时间表触发，目标切换为 %s", desired ? "开机" : "关机");
                            start_action(desired);
                        }
                    }
                } else {
                    taskENTER_CRITICAL(&s_state_lock);
                    s_rules_changed = false;
                    taskEXIT_CRITICAL(&s_state_lock);
                }
            }
        }
    }

    if (wifi_up) {
        int64_t probe_interval = (s_action != ACTION_IDLE)
                               ? NAS_ACTION_PROBE_INTERVAL_MS
                               : NAS_IDLE_PROBE_INTERVAL_MS;
        if (now >= s_next_probe_ms) {
            s_next_probe_ms = now + probe_interval;
            update_online_state();
        }
        action_tick(now);
    }

    if (now >= s_next_status_log_ms) {
        s_next_status_log_ms = now + NAS_STATUS_LOG_INTERVAL_MS;
        log_status();
    }
}

bool nas_ctl_is_busy(void)
{
    return s_action != ACTION_IDLE;
}

bool nas_ctl_is_online(void)
{
    return s_online;
}

bool nas_ctl_desired_state(bool *valid)
{
    if (valid != NULL) {
        *valid = s_desired_valid;
    }
    return s_desired;
}

const char *nas_ctl_action_str(void)
{
    switch (s_action) {
    case ACTION_WAIT_ON:
        return "wait_on";
    case ACTION_WAIT_OFF:
        return "wait_off";
    case ACTION_OFF_DELAY:
        return "off_pending";
    case ACTION_FN_WAIT_ON:
        return "fn_wait_on";
    case ACTION_FN_RUN:
        return s_fn_enable ? "fn_on" : "fn_off";
    default:
        return "idle";
    }
}

size_t nas_ctl_get_rules(nas_schedule_rule_t *out, size_t max)
{
    taskENTER_CRITICAL(&s_state_lock);
    size_t n = s_rule_count;
    if (n > max) {
        n = max;
    }
    if (out != NULL && n > 0) {
        memcpy(out, s_rules, n * sizeof(out[0]));
    }
    taskEXIT_CRITICAL(&s_state_lock);
    return n;
}

esp_err_t nas_ctl_set_rules(const nas_schedule_rule_t *rules, size_t count)
{
    if (!rules_valid(rules, count)) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = rules_save_nvs(rules, count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving schedule to NVS failed: %s", esp_err_to_name(err));
        event_log_add("保存时间表失败：%s", esp_err_to_name(err));
        return err;
    }

    taskENTER_CRITICAL(&s_state_lock);
    memcpy(s_rules, rules, count * sizeof(s_rules[0]));
    s_rule_count = count;
    s_rules_changed = true;
    taskEXIT_CRITICAL(&s_state_lock);

    ESP_LOGI(TAG, "schedule updated: %u rule(s) saved to NVS", (unsigned)count);
    event_log_add("时间表已保存（%u 条规则）", (unsigned)count);
    return ESP_OK;
}

static esp_err_t queue_manual_action(manual_action_t action)
{
    if (!wifi_mgr_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t result = ESP_OK;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_action != ACTION_IDLE || s_manual_action != MANUAL_NONE) {
        result = ESP_ERR_INVALID_STATE;
    } else {
        s_manual_action = action;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    return result;
}

esp_err_t nas_ctl_request_power(bool on)
{
    return queue_manual_action(on ? MANUAL_POWER_ON : MANUAL_POWER_OFF);
}

esp_err_t nas_ctl_request_fnconnect(bool on)
{
    return queue_manual_action(on ? MANUAL_FN_ON : MANUAL_FN_OFF);
}
