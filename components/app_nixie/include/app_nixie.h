// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_nixie *app_nixie_handle_t;

typedef struct {
    uint8_t theme;
    uint8_t layout;
    uint8_t font;
    bool mercury_glow;
    bool flicker;
    uint8_t brightness_level;
    uint8_t hours;
    uint8_t minutes;
    uint8_t active_page;
    esp_gsp_err_t last_error;
} app_nixie_snapshot_t;

/** Create the portable Nixie clock & menu controller bound to a GSP UI handle. */
esp_gsp_err_t app_nixie_create(esp_gsp_handle_t ui, app_nixie_handle_t *out_handle);

/** Read an immutable snapshot of current controller state for diagnostics/sim. */
esp_gsp_err_t app_nixie_read(app_nixie_handle_t handle, app_nixie_snapshot_t *out_snapshot);

/** Notify controller that host/RPC synchronized wall-clock UTC time. */
void app_nixie_notify_time_synced(app_nixie_handle_t handle);

/** Trigger a Steins;Gate worldline divergence jump (e.g. from shake or RPC). */
void app_nixie_trigger_worldline(app_nixie_handle_t handle);

/** Destroy controller and release all timers, renderers and memory. */
esp_gsp_err_t app_nixie_destroy(app_nixie_handle_t *handle);

#ifdef __cplusplus
}
#endif
