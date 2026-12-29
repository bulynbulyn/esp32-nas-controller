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
