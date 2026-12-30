#pragma once

#include <stdint.h>
#include "secrets.h"

/* ---------------- NAS ----------------
 * The defaults below are placeholders. Define the real values in main/secrets.h
 * to override them; secrets.h is ignored by git.
 */
#ifndef NAS_IP_ADDR
#define NAS_IP_ADDR              "192.168.1.100"
#endif
#ifndef NAS_SSH_PORT
#define NAS_SSH_PORT             22
#endif
#ifndef NAS_SSH_USER
#define NAS_SSH_USER             "espctl"
#endif
#ifndef NAS_FN_SSH_USER
#define NAS_FN_SSH_USER          "espfn"
#endif
#ifndef NAS_MAC_BYTES
#define NAS_MAC_BYTES            { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF }
#endif
#ifndef NAS_SUBNET_BROADCAST
#define NAS_SUBNET_BROADCAST     "192.168.1.255"
#endif

/* ---------------- device / web ---------------- */
#define DEVICE_HOSTNAME          "fnos-nas-ctl"
#define FW_VERSION               "0.6.1"
#define WEB_SERVER_PORT          80
#define WEB_SCHEDULE_BODY_MAX    4096
#define NAS_MAX_RULES            16

/* ---------------- MQTT remote trigger (optional) ----------------
 * Define MQTT_BROKER_URI in main/secrets.h to enable; use mqtts:// in
 * production so the command token and credentials are encrypted.
 * MQTT_CMD_TOKEN must also be defined (non-empty) and is required in every
 * command payload.
 */
#ifndef MQTT_TOPIC_PREFIX
#define MQTT_TOPIC_PREFIX        "fnos-nas-ctl"
#endif
#ifndef MQTT_CMD_TOKEN
#define MQTT_CMD_TOKEN           ""
#endif
#ifndef MQTT_STATUS_INTERVAL_MS
#define MQTT_STATUS_INTERVAL_MS  30000
#endif

/* ---------------- Bemfa / Mi Home / Xiao Ai (optional) ----------------
 * Create MQTT topics in Bemfa's MQTT device cloud (not the TCP device
 * cloud). To sync a topic to Mi Home it must be a switch: its name has to
 * end in "006" and use string messages, for example "nas_power006". Fill in
 * BEMFA_UID and one or both topics in main/secrets.h to enable this bridge;
 * with no UID/topics it stays disabled.
 *
 * BEMFA_TOPIC_POWER: "on" powers the NAS on (WOL); "off" requests a manual
 *                    power-off (30 s countdown, same as web/API/MQTT).
 * BEMFA_TOPIC_FN:    "on"/"off" starts/stops FN Connect.
 *
 * BEMFA_USE_TLS defaults to 1 (bemfa.com:9503, certificate verified). Set
 * it to 0 in secrets.h only if port 9503 is unreachable; plaintext is not
 * recommended.
 */
#ifndef BEMFA_UID
#define BEMFA_UID                ""
#endif
#ifndef BEMFA_TOPIC_POWER
#define BEMFA_TOPIC_POWER        ""
#endif
#ifndef BEMFA_TOPIC_FN
#define BEMFA_TOPIC_FN           ""
#endif
#ifndef BEMFA_USE_TLS
#define BEMFA_USE_TLS            1
#endif
#define BEMFA_HOST               "bemfa.com"
#define BEMFA_MQTT_PORT_TLS      9503
#define BEMFA_MQTT_PORT_PLAIN    9501
#define BEMFA_POWER_ON_GRACE_MS  (3 * 60 * 1000)

/* ---------------- time ---------------- */
#define TIMEZONE_POSIX           "CST-8"
#define NTP_SERVER_1             "ntp.aliyun.com"
#define NTP_SERVER_2             "ntp.tencent.com"
#define NTP_SERVER_3             "pool.ntp.org"

/* ---------------- schedule ----------------
 * days bitmask: bit0 = Sunday, bit1 = Monday, ... bit6 = Saturday.
 * Current schedule: every day power ON at 08:30, power OFF at 23:00.
 */
typedef enum {
    NAS_ACTION_OFF = 0,
    NAS_ACTION_ON = 1,
} nas_action_t;

typedef struct {
    uint8_t days;
    uint8_t hour;
    uint8_t minute;
    nas_action_t action;
} nas_schedule_rule_t;

#define NAS_SCHEDULE_RULES { \
    { 0x7F, 8, 30, NAS_ACTION_ON }, \
    { 0x7F, 23, 0, NAS_ACTION_OFF }, \
}

/* Once Wi-Fi + time are ready, reconcile the NAS with the current schedule. */
#define NAS_RECONCILE_ON_BOOT    1

/* ---------------- pinned NAS host keys ----------------
 * SHA-256 of each raw OpenSSH host key blob. Any one of these matching the
 * negotiated host key is accepted. Override them in main/secrets.h; the
 * zero defaults are intentionally invalid so SSH verification fails closed.
 * Generate the real arrays with setup/hostkeys-to-c.py.
 */
#ifndef NAS_HOSTKEY_SHA256_ED25519
#define NAS_HOSTKEY_SHA256_ED25519 { \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }
#endif

#ifndef NAS_HOSTKEY_SHA256_ECDSA
#define NAS_HOSTKEY_SHA256_ECDSA { \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }
#endif

#ifndef NAS_HOSTKEY_SHA256_RSA
#define NAS_HOSTKEY_SHA256_RSA { \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, \
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }
#endif

/* ---------------- timing ---------------- */
#define NAS_IDLE_PROBE_INTERVAL_MS   60000
#define NAS_ACTION_PROBE_INTERVAL_MS 3000
#define NAS_OFFLINE_CONFIRM_COUNT    2
#define NAS_ACTION_ON_TIMEOUT_MS     (10 * 60 * 1000)
#define NAS_ACTION_OFF_TIMEOUT_MS    (5 * 60 * 1000)
#define NAS_FNCONNECT_TIMEOUT_MS     (5 * 60 * 1000)
#define NAS_MANUAL_OFF_DELAY_MS      (30 * 1000)
#define NAS_WOL_RETRY_INTERVAL_MS    60000
#define NAS_SSH_RETRY_INTERVAL_MS    60000
#define NAS_STATUS_LOG_INTERVAL_MS   (5 * 60 * 1000)
#define NAS_PROBE_TIMEOUT_MS         1000
#define NAS_SSH_CONNECT_TIMEOUT_MS   5000
#define NAS_SSH_IO_TIMEOUT_MS        20000
#define WIFI_RETRY_INTERVAL_MS       5000

/* ---------------- status LED (ESP32-C3 SuperMini) ---------------- */
#define STATUS_LED_GPIO              8
#define STATUS_LED_ACTIVE_LEVEL      0   /* most SuperMini boards: active low */
