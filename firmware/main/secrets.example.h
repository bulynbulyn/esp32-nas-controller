#pragma once

/*
 * Copy this file to secrets.h and fill in your own values.
 * secrets.h is ignored by git — never commit it.
 */

/* ---------------- Wi-Fi (2.4 GHz only) ---------------- */
#define WIFI_SSID "your-2.4g-ssid"
#define WIFI_PASSWORD "your-wifi-password"

/* Long random token for the web UI / HTTP API (X-Auth-Token). */
#define WEB_TOKEN "change-me-to-a-long-random-token"

/* ---------------- NAS connection ---------------- */
#define NAS_IP_ADDR "192.168.1.100"
#define NAS_SSH_PORT 22
#define NAS_SSH_USER "espctl"
/* Restricted account for FN Connect start/stop/status, created by nas-setup-espctl.sh. */
#define NAS_FN_SSH_USER "espfn"

/* NAS network interface MAC address, used for Wake-on-LAN. */
#define NAS_MAC_BYTES { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF }
#define NAS_SUBNET_BROADCAST "192.168.1.255"

/*
 * NAS SSH host key SHA-256 hashes (raw 32-byte digest of each OpenSSH
 * public key blob). Generate them and append the output to secrets.h:
 *
 *   # run from the repository root
 *   ssh-keyscan -p <NAS_SSH_PORT> <NAS_IP_ADDR> > /tmp/nas-hostkeys.txt
 *   python3 setup/hostkeys-to-c.py /tmp/nas-hostkeys.txt >> firmware/main/secrets.h
 *
 * Do not paste real host keys into this example file. Key types not present
 * on your NAS fall back to the intentionally invalid zero defaults.
 */

/* ---------------- MQTT remote trigger (optional) ----------------
 * Uncomment and fill in to receive commands through an MQTT broker.
 * Use mqtts:// (TLS) in production and a broker/ACL you control. Command
 * payloads must include MQTT_CMD_TOKEN, for example:
 *   {"token":"<MQTT_CMD_TOKEN>","action":"fnconnect_on"}
 * Generate the token with: openssl rand -hex 24
 * Use a unique topic prefix such as "fnos-nas-ctl/<random>".
 *
 * #define MQTT_BROKER_URI "mqtts://broker.example.com:8883"
 * #define MQTT_USERNAME "device-user"
 * #define MQTT_PASSWORD "broker-password"
 * #define MQTT_TOPIC_PREFIX "fnos-nas-ctl/change-me"
 * #define MQTT_CMD_TOKEN "change-me-to-a-long-random-token"
 */

/* ---------------- Bemfa / Mi Home / Xiao Ai (optional) ----------------
 * Create topics in Bemfa's MQTT device cloud first (not the TCP cloud).
 * Each topic must be an MQTT topic with string messages and a name ending
 * in 006 (switch), for example "nas_power006" and "nas_fn006"; the topic
 * nickname becomes the device name shown to Xiao Ai.
 *
 * BEMFA_TOPIC_POWER maps "on"/"off" to NAS power on/off.
 * BEMFA_TOPIC_FN maps "on"/"off" to FN Connect on/off (optional).
 *
 * BEMFA_USE_TLS defaults to 1 (TLS on port 9503). Set it to 0 only if the
 * TLS port is unreachable. The UID is the private key from the Bemfa
 * console; do not commit or share it.
 *
 * #define BEMFA_UID "your-bemfa-uid"
 * #define BEMFA_TOPIC_POWER "nas_power006"
 * #define BEMFA_TOPIC_FN "nas_fn006"
 * #define BEMFA_USE_TLS 1
 */
