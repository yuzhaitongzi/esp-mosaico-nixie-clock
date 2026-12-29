// SPDX-License-Identifier: Apache-2.0
#include <string.h>
#include <sys/time.h>

#include "app_config.h"
#include "app_display.h"
#include "app_nixie.h"
#include "esp_gsp_debug.h"
#include "esp_iris.h"
#include "esp_iris_service_profiles.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "mbedtls/platform_util.h"
#include "nvs_flash.h"
#include "ui_bundle.h"

static const char *TAG = "nixie_clock";

static struct {
    esp_gsp_handle_t ui;
    app_nixie_handle_t controller;
} application;

static bool pointer_coordinates(const esp_iris_rpc_request_t *request,
                                int16_t *out_x, int16_t *out_y)
{
    if (!request || !out_x || !out_y ||
        request->payload_size != ESP_IRIS_POINTER_MESSAGE_SIZE) {
        return false;
    }
    *out_x = (int16_t)((uint16_t)request->payload[2] |
                       ((uint16_t)request->payload[3] << 8));
    *out_y = (int16_t)((uint16_t)request->payload[4] |
                       ((uint16_t)request->payload[5] << 8));
    return true;
}

static esp_err_t debug_pointer_rpc(const esp_iris_rpc_request_t *request,
                                   uint8_t *response,
                                   size_t response_capacity,
                                   size_t *response_size,
                                   void *user_ctx)
{
    (void)response;
    (void)response_capacity;
    (void)user_ctx;
    int16_t x = 0, y = 0;
    if (!response_size || !pointer_coordinates(request, &x, &y) ||
        request->payload[0] > 2U) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_gsp_err_t err = esp_gsp_inject_touch(
        application.ui, x, y, request->payload[0] != 2U);
    *response_size = 0;
    return err == ESP_GSP_OK ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t debug_tap_rpc(const esp_iris_rpc_request_t *request,
                               uint8_t *response,
                               size_t response_capacity,
                               size_t *response_size,
                               void *user_ctx)
{
    (void)response;
    (void)response_capacity;
    (void)user_ctx;
    int16_t x = 0, y = 0;
    if (!response_size || !pointer_coordinates(request, &x, &y)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_gsp_err_t err = esp_gsp_inject_touch(application.ui, x, y, true);
    if (err == ESP_GSP_OK) {
        vTaskDelay(pdMS_TO_TICKS(60));
        err = esp_gsp_inject_touch(application.ui, x, y, false);
    }
    *response_size = 0;
    return err == ESP_GSP_OK ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t debug_swipe_rpc(const esp_iris_rpc_request_t *request,
                                 uint8_t *response,
                                 size_t response_capacity,
                                 size_t *response_size,
                                 void *user_ctx)
{
    (void)response;
    (void)response_capacity;
    (void)user_ctx;
    if (!request || !response_size ||
        request->payload_size != ESP_IRIS_POINTER_MESSAGE_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }
    const int16_t x0 = (int16_t)((uint16_t)request->payload[2] | ((uint16_t)request->payload[3] << 8));
    const int16_t y0 = (int16_t)((uint16_t)request->payload[4] | ((uint16_t)request->payload[5] << 8));
    const int16_t x1 = (int16_t)((uint16_t)request->payload[6] | ((uint16_t)request->payload[7] << 8));
    const int16_t y1 = (int16_t)((uint16_t)request->payload[8] | ((uint16_t)request->payload[9] << 8));
    uint8_t steps = request->payload[10];
    uint8_t step_ms = request->payload[11];
    if (steps < 2U) steps = 2U;
    if (steps > 60U) steps = 60U;
    if (step_ms < 8U) step_ms = 8U;
    if (step_ms > 40U) step_ms = 40U;

    esp_gsp_err_t err = ESP_GSP_OK;
    for (uint8_t i = 0; i <= steps; ++i) {
        const int16_t x = (int16_t)(x0 + (int32_t)(x1 - x0) * i / steps);
        const int16_t y = (int16_t)(y0 + (int32_t)(y1 - y0) * i / steps);
        err = esp_gsp_inject_touch(application.ui, x, y, true);
        if (err != ESP_GSP_OK) break;
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }
    if (err == ESP_GSP_OK) {
        err = esp_gsp_inject_touch(application.ui, x1, y1, false);
    }
    *response_size = 0;
    return err == ESP_GSP_OK ? ESP_OK : ESP_ERR_INVALID_STATE;
}

/* Optional USB wall-clock sync RPC (service=4097, method=4): 8-byte int64 UTC epoch. */
static esp_err_t debug_set_time_rpc(const esp_iris_rpc_request_t *request,
                                    uint8_t *response,
                                    size_t response_capacity,
                                    size_t *response_size,
                                    void *user_ctx)
{
    (void)response;
    (void)response_capacity;
    (void)user_ctx;
    if (!request || !response_size || request->payload_size < 8U) {
        return ESP_ERR_INVALID_ARG;
    }
    int64_t unix_sec = 0;
    memcpy(&unix_sec, request->payload, sizeof(unix_sec));
    const struct timeval tv = {
        .tv_sec = (time_t)unix_sec,
        .tv_usec = 0,
    };
    (void)settimeofday(&tv, NULL);
    app_nixie_notify_time_synced(application.controller);
    ESP_LOGI(TAG, "Wall-clock synced via RPC: epoch=%lld", (long long)unix_sec);
    *response_size = 0;
    return ESP_OK;
}

/* Optional remote shake / Steins;Gate worldline trigger RPC (service=4097, method=5). */
static esp_err_t debug_worldline_rpc(const esp_iris_rpc_request_t *request,
                                     uint8_t *response,
                                     size_t response_capacity,
                                     size_t *response_size,
                                     void *user_ctx)
{
    (void)request;
    (void)response;
    (void)response_capacity;
    (void)user_ctx;
    if (!response_size) return ESP_ERR_INVALID_ARG;
    app_nixie_trigger_worldline(application.controller);
    *response_size = 0;
    return ESP_OK;
}

void app_main(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    ESP_ERROR_CHECK(nvs_flash_init());
    /* Keep Vibe Mode recovery reachable even if UI fails to start. */
    iris_ota_support_start();

    app_config_wifi_t wifi;
    (void)app_config_load_wifi(&wifi);
    mbedtls_platform_zeroize(&wifi, sizeof(wifi));

    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    (void)esp_gsp_config_set(&config, ESP_GSP_FIELD_DRAG_START_PX, 12);
    (void)esp_gsp_config_set(&config, ESP_GSP_FIELD_CANVAS_SLOTS, 4);

    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }

    ESP_ERROR_CHECK(iris_screen_mirror_init());
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&config, &display, &application.ui));
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));
    ESP_ERROR_CHECK(app_nixie_create(application.ui, &application.controller));

    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_rpc_register(ESP_IRIS_POINTER_SERVICE_ID,
                                                        ESP_IRIS_POINTER_METHOD_ID,
                                                        debug_pointer_rpc, NULL));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_rpc_register(ESP_IRIS_POINTER_SERVICE_ID, 2U,
                                                        debug_tap_rpc, NULL));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_rpc_register(ESP_IRIS_POINTER_SERVICE_ID, 3U,
                                                        debug_swipe_rpc, NULL));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_rpc_register(ESP_IRIS_POINTER_SERVICE_ID, 4U,
                                                        debug_set_time_rpc, NULL));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_rpc_register(ESP_IRIS_POINTER_SERVICE_ID, 5U,
                                                        debug_worldline_rpc, NULL));

    ESP_LOGI(TAG, "Nixie Clock ready");
}
