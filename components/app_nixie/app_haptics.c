// SPDX-License-Identifier: Apache-2.0

#include "app_haptics.h"

#ifdef ESP_PLATFORM
#include <stdbool.h>
#include <stdint.h>

#include "bsp/motor.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "nixie_haptics";

typedef struct {
    uint8_t strength;
    uint32_t duration_us;
} haptic_profile_t;

static const haptic_profile_t PROFILES[] = {
    [NIXIE_HAPTIC_TAP]    = { .strength = 72U,  .duration_us = 18000U },
    [NIXIE_HAPTIC_SWITCH] = { .strength = 84U,  .duration_us = 22000U },
    [NIXIE_HAPTIC_SLOT]   = { .strength = 92U,  .duration_us = 28000U },
    [NIXIE_HAPTIC_ALARM]  = { .strength = 100U, .duration_us = 260000U },
};

static struct {
    bool ready;
    esp_timer_handle_t stop_timer;
} s_haptics;

static void haptic_stop_cb(void *arg)
{
    (void)arg;
    (void)bsp_motor_set_strength(0U);
}

void nixie_haptics_init(void)
{
    if (s_haptics.ready) return;
    if (bsp_motor_init() != ESP_OK) {
        ESP_LOGW(TAG, "motor unavailable");
        return;
    }
    (void)bsp_motor_set_strength(0U);
    const esp_timer_create_args_t args = {
        .callback = haptic_stop_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "nx_haptic",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_haptics.stop_timer) != ESP_OK) {
        return;
    }
    s_haptics.ready = true;
}

void nixie_haptics_play(nixie_haptic_effect_t effect)
{
    if (!s_haptics.ready || (unsigned)effect >= (sizeof(PROFILES) / sizeof(PROFILES[0]))) {
        return;
    }
    const haptic_profile_t *p = &PROFILES[effect];
    (void)esp_timer_stop(s_haptics.stop_timer);
    (void)bsp_motor_set_strength(p->strength);
    (void)esp_timer_start_once(s_haptics.stop_timer, (uint64_t)p->duration_us);
}

void nixie_haptics_deinit(void)
{
    if (!s_haptics.ready) return;
    if (s_haptics.stop_timer) {
        (void)esp_timer_stop(s_haptics.stop_timer);
        (void)esp_timer_delete(s_haptics.stop_timer);
        s_haptics.stop_timer = NULL;
    }
    (void)bsp_motor_set_strength(0U);
    s_haptics.ready = false;
}
#else
void nixie_haptics_init(void) {}
void nixie_haptics_play(nixie_haptic_effect_t effect) { (void)effect; }
void nixie_haptics_deinit(void) {}
#endif
