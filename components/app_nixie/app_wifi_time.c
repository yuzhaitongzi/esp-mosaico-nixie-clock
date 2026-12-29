// SPDX-License-Identifier: Apache-2.0

#include "app_wifi_time.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#ifdef ESP_PLATFORM
#include "app_config.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

static const char *TAG = "nixie_wifi";

#define WIFI_TASK_STACK_BYTES 6144U
#define WIFI_TASK_PRIO        3U
#define WIFI_BOOT_DELAY_MS    900U
#define WIFI_MAX_RETRIES      2U
#define WIFI_NVS_NS           "nixie_wifi"

enum {
    CMD_NONE = 0,
    CMD_SCAN = 1 << 0,
    CMD_CONNECT = 1 << 1,
    CMD_DISCONNECT = 1 << 2,
    CMD_SYNC_NTP = 1 << 3,
};

static struct {
    SemaphoreHandle_t lock;
    TaskHandle_t task;
    bool running;
    bool wifi_started;
    bool sntp_inited;
    bool user_disconnecting;
    bool scan_after_disconnect;
    uint8_t retry_count;

    uint32_t pending_cmds;
    char req_ssid[33];
    char req_pass[65];
    char saved_pass[65];

    app_wifi_snapshot_t snap;
    atomic_bool time_just_synced;
} s_wf;

static void lock_wf(void)
{
    if (s_wf.lock) {
        xSemaphoreTake(s_wf.lock, portMAX_DELAY);
    }
}

static void unlock_wf(void)
{
    if (s_wf.lock) {
        xSemaphoreGive(s_wf.lock);
    }
}

static bool load_saved_wifi(char *out_ssid, size_t ssid_cap,
                            char *out_pass, size_t pass_cap)
{
    out_ssid[0] = '\0';
    out_pass[0] = '\0';

    nvs_handle_t h = 0;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t slen = ssid_cap;
        size_t plen = pass_cap;
        esp_err_t e1 = nvs_get_str(h, "ssid", out_ssid, &slen);
        esp_err_t e2 = nvs_get_str(h, "pass", out_pass, &plen);
        nvs_close(h);
        if (e1 == ESP_OK && out_ssid[0] != '\0') {
            if (e2 != ESP_OK) {
                out_pass[0] = '\0';
            }
            return true;
        }
    }

    /* Fall back to Vibe Mode shared Wi-Fi credentials if configured. */
    app_config_wifi_t shared;
    if (app_config_load_wifi(&shared) == ESP_OK && shared.ssid[0] != '\0') {
        strlcpy(out_ssid, shared.ssid, ssid_cap);
        strlcpy(out_pass, shared.password, pass_cap);
        mbedtls_platform_zeroize(&shared, sizeof(shared));
        return true;
    }
    mbedtls_platform_zeroize(&shared, sizeof(shared));
    return false;
}

static void save_wifi_nvs(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) return;
    nvs_handle_t h = 0;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    (void)nvs_set_str(h, "ssid", ssid);
    (void)nvs_set_str(h, "pass", pass ? pass : "");
    (void)nvs_commit(h);
    nvs_close(h);
}

static void sntp_sync_cb(struct timeval *tv)
{
    int64_t epoch = tv ? (int64_t)tv->tv_sec : (int64_t)time(NULL);
    lock_wf();
    s_wf.snap.ntp_synced = true;
    s_wf.snap.last_sync_epoch = epoch;
    strlcpy(s_wf.snap.status_note, "网络校时已完成", sizeof(s_wf.snap.status_note));
    unlock_wf();
    atomic_store(&s_wf.time_just_synced, true);
    ESP_LOGI(TAG, "SNTP wall-clock synced: epoch=%lld", (long long)epoch);
}

static void start_or_restart_sntp(void)
{
    if (!s_wf.sntp_inited) {
        esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
            3, ESP_SNTP_SERVER_LIST("ntp.aliyun.com", "ntp.tencent.com", "pool.ntp.org"));
        cfg.sync_cb = sntp_sync_cb;
        cfg.start = true;
        cfg.wait_for_sync = false;
        if (esp_netif_sntp_init(&cfg) == ESP_OK) {
            s_wf.sntp_inited = true;
            ESP_LOGI(TAG, "SNTP started (aliyun/tencent/pool)");
        } else {
            ESP_LOGW(TAG, "SNTP init failed");
        }
    } else {
        (void)esp_netif_sntp_start();
        ESP_LOGI(TAG, "SNTP refresh triggered");
    }
}

static const char *disconnect_reason_cn(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_AKMP_INVALID:
        return "密码错误或认证失败";
    case WIFI_REASON_NO_AP_FOUND:
        return "未找到该 2.4G 热点";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_BEACON_TIMEOUT:
        return "信号较弱，连接超时";
    default:
        return "连接已断开，请重试";
    }
}

static void populate_scan_results(void)
{
    uint16_t raw_count = 0;
    if (esp_wifi_scan_get_ap_num(&raw_count) != ESP_OK) {
        raw_count = 0;
    }
    if (raw_count > 32U) raw_count = 32U;

    wifi_ap_record_t *recs = NULL;
    if (raw_count > 0U) {
        recs = calloc(raw_count, sizeof(wifi_ap_record_t));
        if (!recs) {
            raw_count = 0;
        } else if (esp_wifi_scan_get_ap_records(&raw_count, recs) != ESP_OK) {
            raw_count = 0;
        }
    }

    app_wifi_ap_t dedup[APP_WIFI_MAX_APS];
    uint32_t out_count = 0U;

    for (uint16_t i = 0; i < raw_count; ++i) {
        char ssid[33];
        memcpy(ssid, recs[i].ssid, 32);
        ssid[32] = '\0';
        if (ssid[0] == '\0') continue;

        /* Deduplicate by SSID, keeping the strongest RSSI entry. */
        int found = -1;
        for (uint32_t j = 0; j < out_count; ++j) {
            if (strcmp(dedup[j].ssid, ssid) == 0) {
                found = (int)j;
                break;
            }
        }
        if (found >= 0) {
            if (recs[i].rssi > dedup[found].rssi) {
                dedup[found].rssi = recs[i].rssi;
                dedup[found].secured = (recs[i].authmode != WIFI_AUTH_OPEN);
            }
            continue;
        }
        if (out_count < APP_WIFI_MAX_APS) {
            strlcpy(dedup[out_count].ssid, ssid, sizeof(dedup[out_count].ssid));
            dedup[out_count].rssi = recs[i].rssi;
            dedup[out_count].secured = (recs[i].authmode != WIFI_AUTH_OPEN);
            out_count++;
        }
    }
    free(recs);

    /* Insertion sort by RSSI descending (strongest signal first). */
    for (uint32_t i = 1; i < out_count; ++i) {
        app_wifi_ap_t key = dedup[i];
        int j = (int)i - 1;
        while (j >= 0 && dedup[j].rssi < key.rssi) {
            dedup[j + 1] = dedup[j];
            j--;
        }
        dedup[j + 1] = key;
    }

    lock_wf();
    s_wf.snap.scanning = false;
    s_wf.snap.ap_count = out_count;
    if (out_count > 0U) {
        memcpy(s_wf.snap.aps, dedup, out_count * sizeof(app_wifi_ap_t));
    }
    if (s_wf.snap.state == APP_WIFI_SCANNING) {
        s_wf.snap.state = s_wf.snap.ip_str[0] ? APP_WIFI_CONNECTED : APP_WIFI_IDLE;
    }
    if (!s_wf.snap.ip_str[0] && s_wf.snap.state != APP_WIFI_CONNECTING &&
        s_wf.snap.state != APP_WIFI_ERROR) {
        if (out_count > 0U) {
            snprintf(s_wf.snap.status_note, sizeof(s_wf.snap.status_note),
                     "发现 %u 个网络，点选即可连接", (unsigned)out_count);
        } else {
            strlcpy(s_wf.snap.status_note, "未发现 2.4G 网络，点刷新重试",
                    sizeof(s_wf.snap.status_note));
        }
    }
    unlock_wf();
    ESP_LOGI(TAG, "Wi-Fi scan complete: %u unique APs", (unsigned)out_count);
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_SCAN_DONE) {
            populate_scan_results();
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *ev = data;
            const uint8_t reason = ev ? ev->reason : 0U;
            bool should_retry = false;
            bool should_scan = false;

            lock_wf();
            const bool intentional = s_wf.user_disconnecting;
            should_scan = s_wf.scan_after_disconnect;
            s_wf.scan_after_disconnect = false;
            s_wf.snap.ip_str[0] = '\0';

            if (intentional) {
                s_wf.user_disconnecting = false;
                s_wf.retry_count = 0U;
                if (s_wf.snap.state != APP_WIFI_CONNECTING) {
                    s_wf.snap.state = APP_WIFI_IDLE;
                    s_wf.snap.current_ssid[0] = '\0';
                    strlcpy(s_wf.snap.status_note, "已断开 Wi-Fi", sizeof(s_wf.snap.status_note));
                }
            } else if (s_wf.snap.state == APP_WIFI_CONNECTING &&
                       s_wf.retry_count < WIFI_MAX_RETRIES &&
                       reason != WIFI_REASON_NO_AP_FOUND &&
                       reason != WIFI_REASON_AUTH_FAIL) {
                s_wf.retry_count++;
                should_retry = true;
            } else {
                s_wf.retry_count = 0U;
                s_wf.snap.state = APP_WIFI_ERROR;
                strlcpy(s_wf.snap.status_note, disconnect_reason_cn(reason),
                        sizeof(s_wf.snap.status_note));
            }
            unlock_wf();

            if (should_retry) {
                ESP_LOGI(TAG, "Retrying Wi-Fi connect (reason=%u)", (unsigned)reason);
                (void)esp_wifi_connect();
            } else if (should_scan) {
                s_wf.pending_cmds |= CMD_SCAN;
                if (s_wf.task) xTaskNotifyGive(s_wf.task);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        char ipbuf[20] = "";
        if (ev) {
            snprintf(ipbuf, sizeof(ipbuf), IPSTR, IP2STR(&ev->ip_info.ip));
        }

        char ssid_to_save[33];
        char pass_to_save[65];
        lock_wf();
        s_wf.retry_count = 0U;
        s_wf.user_disconnecting = false;
        s_wf.snap.state = APP_WIFI_CONNECTED;
        strlcpy(s_wf.snap.ip_str, ipbuf, sizeof(s_wf.snap.ip_str));
        strlcpy(s_wf.snap.saved_ssid, s_wf.snap.current_ssid, sizeof(s_wf.snap.saved_ssid));
        s_wf.snap.has_saved = (s_wf.snap.saved_ssid[0] != '\0');
        strlcpy(s_wf.saved_pass, s_wf.req_pass, sizeof(s_wf.saved_pass));
        strlcpy(ssid_to_save, s_wf.snap.current_ssid, sizeof(ssid_to_save));
        strlcpy(pass_to_save, s_wf.req_pass, sizeof(pass_to_save));
        strlcpy(s_wf.snap.status_note, "正在同步网络时间...", sizeof(s_wf.snap.status_note));
        s_wf.pending_cmds |= CMD_SYNC_NTP;
        unlock_wf();

        save_wifi_nvs(ssid_to_save, pass_to_save);
        mbedtls_platform_zeroize(pass_to_save, sizeof(pass_to_save));
        ESP_LOGI(TAG, "Wi-Fi connected: SSID=%s IP=%s", ssid_to_save, ipbuf);

        if (s_wf.task) xTaskNotifyGive(s_wf.task);
    }
}

static void exec_connect(const char *ssid, const char *pass)
{
    if (!s_wf.wifi_started || !ssid || !ssid[0]) return;

    (void)esp_wifi_scan_stop();

    lock_wf();
    s_wf.user_disconnecting = true;
    s_wf.retry_count = 0U;
    s_wf.snap.scanning = false;
    s_wf.snap.state = APP_WIFI_CONNECTING;
    s_wf.snap.ip_str[0] = '\0';
    strlcpy(s_wf.snap.current_ssid, ssid, sizeof(s_wf.snap.current_ssid));
    strlcpy(s_wf.snap.status_note, "正在连接热点并获取 IP...", sizeof(s_wf.snap.status_note));
    unlock_wf();

    (void)esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(60));

    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    if (pass && pass[0]) {
        strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
        cfg.sta.threshold.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    } else {
        cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;

    lock_wf();
    s_wf.user_disconnecting = false;
    unlock_wf();

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
        lock_wf();
        s_wf.snap.state = APP_WIFI_ERROR;
        strlcpy(s_wf.snap.status_note, "连接启动失败，请重试", sizeof(s_wf.snap.status_note));
        unlock_wf();
    }
}

static void exec_scan(void)
{
    if (!s_wf.wifi_started) return;

    lock_wf();
    const bool busy_connecting = (s_wf.snap.state == APP_WIFI_CONNECTING);
    if (busy_connecting) {
        s_wf.user_disconnecting = true;
        s_wf.scan_after_disconnect = true;
    } else {
        s_wf.snap.scanning = true;
        if (s_wf.snap.state != APP_WIFI_CONNECTED) {
            s_wf.snap.state = APP_WIFI_SCANNING;
            strlcpy(s_wf.snap.status_note, "正在扫描附近 2.4G 网络...", sizeof(s_wf.snap.status_note));
        }
    }
    unlock_wf();

    if (busy_connecting) {
        (void)esp_wifi_disconnect();
        return;
    }

    wifi_scan_config_t sc = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 60,
        .scan_time.active.max = 180,
    };
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
        lock_wf();
        s_wf.snap.scanning = false;
        if (s_wf.snap.state == APP_WIFI_SCANNING) {
            s_wf.snap.state = s_wf.snap.ip_str[0] ? APP_WIFI_CONNECTED : APP_WIFI_IDLE;
            strlcpy(s_wf.snap.status_note, "扫描繁忙，请稍后再试", sizeof(s_wf.snap.status_note));
        }
        unlock_wf();
    }
}

static void wifi_worker_task(void *arg)
{
    (void)arg;
    /* Wait for USB Iris + first display frame before touching Wi-Fi radio. */
    vTaskDelay(pdMS_TO_TICKS(WIFI_BOOT_DELAY_MS));
    if (!s_wf.running) {
        vTaskDelete(NULL);
        return;
    }

    setenv("TZ", "CST-8", 1);
    tzset();

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "esp_netif_init: %s", esp_err_to_name(err));
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "event_loop: %s", esp_err_to_name(err));
    }

    if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == NULL) {
        (void)esp_netif_create_default_wifi_sta();
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        lock_wf();
        s_wf.snap.state = APP_WIFI_ERROR;
        strlcpy(s_wf.snap.status_note, "Wi-Fi 模块初始化失败", sizeof(s_wf.snap.status_note));
        unlock_wf();
        s_wf.task = NULL;
        vTaskDelete(NULL);
        return;
    }

    (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL);
    (void)esp_wifi_set_storage(WIFI_STORAGE_RAM);
    (void)esp_wifi_set_mode(WIFI_MODE_STA);
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
        s_wf.task = NULL;
        vTaskDelete(NULL);
        return;
    }

    s_wf.wifi_started = true;
    ESP_LOGI(TAG, "Wi-Fi STA started cleanly");

    char saved_ssid[33];
    char saved_pass[65];
    const bool has_saved = load_saved_wifi(saved_ssid, sizeof(saved_ssid),
                                           saved_pass, sizeof(saved_pass));

    lock_wf();
    s_wf.snap.ready = true;
    s_wf.snap.has_saved = has_saved;
    if (has_saved) {
        strlcpy(s_wf.snap.saved_ssid, saved_ssid, sizeof(s_wf.snap.saved_ssid));
        strlcpy(s_wf.saved_pass, saved_pass, sizeof(s_wf.saved_pass));
        strlcpy(s_wf.req_ssid, saved_ssid, sizeof(s_wf.req_ssid));
        strlcpy(s_wf.req_pass, saved_pass, sizeof(s_wf.req_pass));
        s_wf.pending_cmds |= CMD_CONNECT;
    } else {
        strlcpy(s_wf.snap.status_note, "点击刷新扫描附近 2.4G 网络",
                sizeof(s_wf.snap.status_note));
    }
    unlock_wf();
    mbedtls_platform_zeroize(saved_pass, sizeof(saved_pass));

    while (s_wf.running) {
        uint32_t cmds = 0U;
        char c_ssid[33] = "";
        char c_pass[65] = "";

        lock_wf();
        cmds = s_wf.pending_cmds;
        s_wf.pending_cmds = 0U;
        if (cmds & CMD_CONNECT) {
            strlcpy(c_ssid, s_wf.req_ssid, sizeof(c_ssid));
            strlcpy(c_pass, s_wf.req_pass, sizeof(c_pass));
        }
        unlock_wf();

        if (cmds & CMD_DISCONNECT) {
            lock_wf();
            s_wf.user_disconnecting = true;
            unlock_wf();
            (void)esp_wifi_disconnect();
        }
        if (cmds & CMD_CONNECT) {
            exec_connect(c_ssid, c_pass);
            mbedtls_platform_zeroize(c_pass, sizeof(c_pass));
        }
        if (cmds & CMD_SYNC_NTP) {
            start_or_restart_sntp();
        }
        if (cmds & CMD_SCAN) {
            exec_scan();
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
    }

    s_wf.task = NULL;
    vTaskDelete(NULL);
}

void app_wifi_time_init(void)
{
    if (s_wf.running) return;
    memset(&s_wf, 0, sizeof(s_wf));
    atomic_init(&s_wf.time_just_synced, false);
    s_wf.lock = xSemaphoreCreateMutex();
    s_wf.running = true;
    strlcpy(s_wf.snap.status_note, "正在启动无线模块...", sizeof(s_wf.snap.status_note));

    if (xTaskCreate(wifi_worker_task, "nixie_wifi", WIFI_TASK_STACK_BYTES,
                    NULL, WIFI_TASK_PRIO, &s_wf.task) != pdPASS) {
        ESP_LOGW(TAG, "Failed to create Wi-Fi worker task");
        s_wf.running = false;
    }
}

void app_wifi_time_deinit(void)
{
    s_wf.running = false;
    if (s_wf.task) {
        xTaskNotifyGive(s_wf.task);
    }
}

void app_wifi_time_request_scan(void)
{
    lock_wf();
    s_wf.pending_cmds |= CMD_SCAN;
    unlock_wf();
    if (s_wf.task) xTaskNotifyGive(s_wf.task);
}

void app_wifi_time_connect(const char *ssid, const char *password)
{
    if (!ssid || !ssid[0]) return;
    lock_wf();
    strlcpy(s_wf.req_ssid, ssid, sizeof(s_wf.req_ssid));
    strlcpy(s_wf.req_pass, password ? password : "", sizeof(s_wf.req_pass));
    s_wf.pending_cmds |= CMD_CONNECT;
    unlock_wf();
    if (s_wf.task) xTaskNotifyGive(s_wf.task);
}

void app_wifi_time_reconnect_saved(void)
{
    lock_wf();
    if (s_wf.snap.has_saved && s_wf.snap.saved_ssid[0]) {
        strlcpy(s_wf.req_ssid, s_wf.snap.saved_ssid, sizeof(s_wf.req_ssid));
        strlcpy(s_wf.req_pass, s_wf.saved_pass, sizeof(s_wf.req_pass));
        s_wf.pending_cmds |= CMD_CONNECT;
    } else {
        s_wf.pending_cmds |= CMD_SCAN;
    }
    unlock_wf();
    if (s_wf.task) xTaskNotifyGive(s_wf.task);
}

void app_wifi_time_disconnect(void)
{
    lock_wf();
    s_wf.pending_cmds |= CMD_DISCONNECT;
    unlock_wf();
    if (s_wf.task) xTaskNotifyGive(s_wf.task);
}

void app_wifi_time_sync_now(void)
{
    lock_wf();
    if (s_wf.snap.state == APP_WIFI_CONNECTED) {
        strlcpy(s_wf.snap.status_note, "正在同步网络时间...", sizeof(s_wf.snap.status_note));
        s_wf.pending_cmds |= CMD_SYNC_NTP;
    }
    unlock_wf();
    if (s_wf.task) xTaskNotifyGive(s_wf.task);
}

void app_wifi_time_get_snapshot(app_wifi_snapshot_t *out)
{
    if (!out) return;
    lock_wf();
    *out = s_wf.snap;
    unlock_wf();
}

bool app_wifi_time_consume_synced(void)
{
    return atomic_exchange(&s_wf.time_just_synced, false);
}

#else /* Host GSP simulator mock implementation */

static struct {
    app_wifi_snapshot_t snap;
    uint32_t action_start_ms;
    bool pending_connect;
    bool pending_scan;
    char pending_pass[65];
    atomic_bool time_just_synced;
} s_sim;

static uint32_t sim_now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint32_t)((uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL);
}

static void sim_populate_aps(void)
{
    static const app_wifi_ap_t MOCK_APS[] = {
        { "NixieLab_2.4G",   -42, true  },
        { "FutureGadgetLab", -55, true  },
        { "Cafe_Open_WiFi",  -63, false },
        { "Mosaico_Studio",  -70, true  },
        { "Office_Guest",    -76, false },
        { "Chrono_Mesh_24",  -82, true  },
    };
    s_sim.snap.ap_count = (uint32_t)(sizeof(MOCK_APS) / sizeof(MOCK_APS[0]));
    memcpy(s_sim.snap.aps, MOCK_APS, sizeof(MOCK_APS));
}

static void sim_advance(void)
{
    const uint32_t now = sim_now_ms();
    if (s_sim.pending_scan && (now - s_sim.action_start_ms) >= 350U) {
        s_sim.pending_scan = false;
        s_sim.snap.scanning = false;
        sim_populate_aps();
        if (s_sim.snap.state == APP_WIFI_SCANNING) {
            s_sim.snap.state = s_sim.snap.ip_str[0] ? APP_WIFI_CONNECTED : APP_WIFI_IDLE;
        }
        if (!s_sim.snap.ip_str[0]) {
            snprintf(s_sim.snap.status_note, sizeof(s_sim.snap.status_note),
                     "发现 %u 个网络，点选即可连接", (unsigned)s_sim.snap.ap_count);
        }
    }
    if (s_sim.pending_connect && (now - s_sim.action_start_ms) >= 550U) {
        s_sim.pending_connect = false;
        if (strcmp(s_sim.pending_pass, "wrongpass") == 0) {
            s_sim.snap.state = APP_WIFI_ERROR;
            s_sim.snap.ip_str[0] = '\0';
            snprintf(s_sim.snap.status_note, sizeof(s_sim.snap.status_note), "密码错误或认证失败");
        } else {
            s_sim.snap.state = APP_WIFI_CONNECTED;
            snprintf(s_sim.snap.ip_str, sizeof(s_sim.snap.ip_str), "192.168.1.42");
            snprintf(s_sim.snap.saved_ssid, sizeof(s_sim.snap.saved_ssid), "%s", s_sim.snap.current_ssid);
            s_sim.snap.has_saved = true;
            s_sim.snap.ntp_synced = true;
            s_sim.snap.last_sync_epoch = (int64_t)time(NULL);
            snprintf(s_sim.snap.status_note, sizeof(s_sim.snap.status_note), "网络校时已完成");
            atomic_store(&s_sim.time_just_synced, true);
        }
    }
}

void app_wifi_time_init(void)
{
    memset(&s_sim, 0, sizeof(s_sim));
    atomic_init(&s_sim.time_just_synced, false);
    s_sim.snap.ready = true;
    s_sim.snap.state = APP_WIFI_IDLE;
    sim_populate_aps();
    snprintf(s_sim.snap.status_note, sizeof(s_sim.snap.status_note),
             "发现 %u 个网络，点选即可连接", (unsigned)s_sim.snap.ap_count);
}

void app_wifi_time_deinit(void) {}

void app_wifi_time_request_scan(void)
{
    s_sim.pending_scan = true;
    s_sim.snap.scanning = true;
    s_sim.action_start_ms = sim_now_ms();
    if (s_sim.snap.state != APP_WIFI_CONNECTED) {
        s_sim.snap.state = APP_WIFI_SCANNING;
        snprintf(s_sim.snap.status_note, sizeof(s_sim.snap.status_note), "正在扫描附近 2.4G 网络...");
    }
}

void app_wifi_time_connect(const char *ssid, const char *password)
{
    if (!ssid || !ssid[0]) return;
    s_sim.pending_scan = false;
    s_sim.snap.scanning = false;
    s_sim.pending_connect = true;
    s_sim.action_start_ms = sim_now_ms();
    s_sim.snap.state = APP_WIFI_CONNECTING;
    s_sim.snap.ip_str[0] = '\0';
    snprintf(s_sim.snap.current_ssid, sizeof(s_sim.snap.current_ssid), "%s", ssid);
    snprintf(s_sim.pending_pass, sizeof(s_sim.pending_pass), "%s", password ? password : "");
    snprintf(s_sim.snap.status_note, sizeof(s_sim.snap.status_note), "正在连接热点并获取 IP...");
}

void app_wifi_time_reconnect_saved(void)
{
    if (s_sim.snap.has_saved && s_sim.snap.saved_ssid[0]) {
        app_wifi_time_connect(s_sim.snap.saved_ssid, s_sim.pending_pass);
    } else {
        app_wifi_time_request_scan();
    }
}

void app_wifi_time_disconnect(void)
{
    s_sim.pending_connect = false;
    s_sim.snap.state = APP_WIFI_IDLE;
    s_sim.snap.current_ssid[0] = '\0';
    s_sim.snap.ip_str[0] = '\0';
    snprintf(s_sim.snap.status_note, sizeof(s_sim.snap.status_note), "已断开 Wi-Fi");
}

void app_wifi_time_sync_now(void)
{
    if (s_sim.snap.state == APP_WIFI_CONNECTED) {
        s_sim.snap.ntp_synced = true;
        s_sim.snap.last_sync_epoch = (int64_t)time(NULL);
        snprintf(s_sim.snap.status_note, sizeof(s_sim.snap.status_note), "网络校时已完成");
        atomic_store(&s_sim.time_just_synced, true);
    }
}

void app_wifi_time_get_snapshot(app_wifi_snapshot_t *out)
{
    if (!out) return;
    sim_advance();
    *out = s_sim.snap;
}

bool app_wifi_time_consume_synced(void)
{
    sim_advance();
    return atomic_exchange(&s_sim.time_just_synced, false);
}

#endif
