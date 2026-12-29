// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_WIFI_MAX_APS 16U

typedef enum {
    APP_WIFI_IDLE = 0,
    APP_WIFI_SCANNING = 1,
    APP_WIFI_CONNECTING = 2,
    APP_WIFI_CONNECTED = 3,
    APP_WIFI_ERROR = 4,
} app_wifi_state_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secured;
} app_wifi_ap_t;

typedef struct {
    app_wifi_state_t state;
    bool ready;
    bool scanning;
    bool ntp_synced;
    bool has_saved;
    char current_ssid[33];
    char saved_ssid[33];
    char ip_str[20];
    char status_note[64];
    int64_t last_sync_epoch;
    uint32_t ap_count;
    app_wifi_ap_t aps[APP_WIFI_MAX_APS];
} app_wifi_snapshot_t;

void app_wifi_time_init(void);
void app_wifi_time_deinit(void);

/* Request an asynchronous 2.4 GHz Wi-Fi scan. Non-blocking. */
void app_wifi_time_request_scan(void);

/* Connect to target SSID with optional password (empty string for open APs). */
void app_wifi_time_connect(const char *ssid, const char *password);

/* Reconnect using saved NVS / Vibe Mode credentials if present. */
void app_wifi_time_reconnect_saved(void);

/* Disconnect active Wi-Fi connection. */
void app_wifi_time_disconnect(void);

/* Trigger an immediate SNTP wall-clock sync while connected. */
void app_wifi_time_sync_now(void);

/* Copy a thread-safe snapshot of Wi-Fi & NTP state. */
void app_wifi_time_get_snapshot(app_wifi_snapshot_t *out);

/* Consume one-shot notification emitted whenever SNTP syncs wall-clock time. */
bool app_wifi_time_consume_synced(void);

#ifdef __cplusplus
}
#endif
