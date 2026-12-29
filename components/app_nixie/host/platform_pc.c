// SPDX-License-Identifier: Apache-2.0
#include <stdio.h>

#include "app_nixie.h"
#include "gsp_sim_bridge.h"

static struct {
    app_nixie_handle_t controller;
} backend;

esp_gsp_err_t gsp_bridge_app_init(esp_gsp_handle_t ui)
{
    return app_nixie_create(ui, &backend.controller);
}

void gsp_bridge_app_deinit(esp_gsp_handle_t ui)
{
    (void)ui;
    app_nixie_snapshot_t snap;
    if (app_nixie_read(backend.controller, &snap) == ESP_GSP_OK) {
        fprintf(stderr,
                "nixie_backend: theme=%u layout=%u font=%u %02u:%02u page=%u err=%d\n",
                (unsigned)snap.theme, (unsigned)snap.layout, (unsigned)snap.font,
                (unsigned)snap.hours, (unsigned)snap.minutes,
                (unsigned)snap.active_page, (int)snap.last_error);
    }
    (void)app_nixie_destroy(&backend.controller);
}
