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

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t count;
    nas_schedule_rule_t rules[NAS_MAX_RULES];
} schedule_blob_t;

extern const uint8_t esp32_nas_rsa_start[] asm("_binary_esp32_nas_rsa_start");
extern const uint8_t esp32_nas_rsa_pub_start[] asm("_binary_esp32_nas_rsa_pub_start");

typedef enum {
    ACTION_IDLE = 0,
    ACTION_WAIT_ON,
    ACTION_WAIT_OFF,
} action_state_t;

static const nas_schedule_rule_t s_default_rules[] = NAS_SCHEDULE_RULES;
static nas_schedule_rule_t s_rules[NAS_MAX_RULES];
static size_t s_rule_count;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_rules_changed;
static volatile bool s_manual_pending;
static volatile bool s_manual_target;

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

static int ssh_shutdown_nas(void)
{
    int sock = -1;
    LIBSSH2_SESSION *session = NULL;
    LIBSSH2_CHANNEL *channel = NULL;
    int rc = -1;
    bool session_ready = false;

    if (!s_ssh_ready) {
        ESP_LOGE(TAG, "libssh2 is not initialized");
        return -1;
    }

    sock = tcp_connect_timeout(NAS_IP_ADDR, NAS_SSH_PORT, NAS_SSH_CONNECT_TIMEOUT_MS);
    if (sock < 0) {
        ESP_LOGW(TAG, "SSH connect to %s:%d failed", NAS_IP_ADDR, NAS_SSH_PORT);
        return -1;
    }

    session = libssh2_session_init();
    if (session == NULL) {
        ESP_LOGE(TAG, "libssh2_session_init failed");
        goto cleanup;
    }
    libssh2_session_set_blocking(session, 1);
    libssh2_session_set_timeout(session, NAS_SSH_IO_TIMEOUT_MS);

    rc = libssh2_session_handshake(session, sock);
    if (rc != 0) {
        log_ssh_error(session, "SSH 握手", rc);
        goto cleanup;
    }
    session_ready = true;

    size_t hostkey_len = 0;
    int hostkey_type = 0;
    const char *hostkey = libssh2_session_hostkey(session, &hostkey_len, &hostkey_type);
    const char *hash = libssh2_hostkey_hash(session, LIBSSH2_HOSTKEY_HASH_SHA256);
    if (hostkey == NULL || hash == NULL ||
        !hostkey_allowed((const uint8_t *)hash)) {
        ESP_LOGE(TAG, "SSH host key verification FAILED (type=%d)", hostkey_type);
        event_log_add("SSH 主机密钥校验失败");
        rc = -1;
        goto cleanup;
    }
    ESP_LOGI(TAG, "SSH host key verified (type=%d)", hostkey_type);
    event_log_add("SSH 主机密钥校验通过（类型 %d）", hostkey_type);

    const char *privkey = (const char *)esp32_nas_rsa_start;
    const char *pubkey = (const char *)esp32_nas_rsa_pub_start;
    rc = libssh2_userauth_publickey_frommemory(
        session,
        NAS_SSH_USER, strlen(NAS_SSH_USER),
        pubkey, strlen(pubkey),
        privkey, strlen(privkey),
        NULL);
    if (rc != 0) {
        log_ssh_error(session, "SSH 公钥认证", rc);
        goto cleanup;
    }
    ESP_LOGI(TAG, "SSH auth OK");
    event_log_add("SSH 登录认证成功");

    channel = libssh2_channel_open_session(session);
    if (channel == NULL) {
        log_ssh_error(session, "SSH 打开会话通道", -1);
        rc = -1;
        goto cleanup;
    }

    /*
     * The NAS authorized_keys entry forces
     * "sudo -n /usr/sbin/poweroff"; OpenSSH ignores this command string.
     */
    rc = libssh2_channel_exec(channel, "poweroff");
    if (rc != 0) {
        log_ssh_error(session, "SSH 执行关机命令", rc);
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
    if (session != NULL) {
        libssh2_session_set_timeout(session, 3000);
        if (channel != NULL) {
            libssh2_channel_free(channel);
        }
        if (session_ready) {
            libssh2_session_disconnect(session, "bye");
        }
        libssh2_session_free(session);
    }
    if (sock >= 0) {
        close(sock);
    }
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

static void action_tick(int64_t now)
{
    if (s_action == ACTION_IDLE) {
        return;
    }
    if (now >= s_action_deadline_ms) {
        ESP_LOGE(TAG, "%s action timed out",
                 s_action == ACTION_WAIT_ON ? "Power-ON" : "Power-OFF");
        event_log_add("%s超时",
                      s_action == ACTION_WAIT_ON ? "开机" : "关机");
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

    const char *action = s_action == ACTION_IDLE ? "idle"
                       : s_action == ACTION_WAIT_ON ? "wait_on" : "wait_off";
    ESP_LOGI(TAG, "status: %s wifi=%s(%s) time_valid=%s nas=%s desired=%s action=%s",
             timebuf,
             wifi_mgr_is_connected() ? "up" : "down", wifi_mgr_ip_str(),
             time_sync_is_valid() ? "yes" : "no",
             s_online ? "online" : "offline",
             s_desired_valid ? (s_desired ? "ON" : "OFF") : "?",
             action);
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
    s_rules_changed = false;
    s_manual_pending = false;
    s_manual_target = false;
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
    bool manual_pending = false;
    bool manual_on = false;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_manual_pending) {
        manual_pending = true;
        manual_on = s_manual_target;
        s_manual_pending = false;
    }
    taskEXIT_CRITICAL(&s_state_lock);

    if (manual_pending && wifi_up) {
        if (s_action == ACTION_IDLE) {
            event_log_add("收到手动%s请求", manual_on ? "开机" : "关机");
            start_action(manual_on);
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
                    start_action(desired);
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
                    ESP_LOGI(TAG, "Schedule transition: desired state -> %s",
                             desired ? "ON" : "OFF");
                    event_log_add("时间表触发，目标切换为 %s", desired ? "开机" : "关机");
                    start_action(desired);
                }
            } else {
                taskENTER_CRITICAL(&s_state_lock);
                s_rules_changed = false;
                taskEXIT_CRITICAL(&s_state_lock);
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

esp_err_t nas_ctl_request_power(bool on)
{
    if (!wifi_mgr_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t result = ESP_OK;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_action != ACTION_IDLE || s_manual_pending) {
        result = ESP_ERR_INVALID_STATE;
    } else {
        s_manual_target = on;
        s_manual_pending = true;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    return result;
}
