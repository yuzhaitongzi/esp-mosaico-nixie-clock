// SPDX-License-Identifier: Apache-2.0
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NIXIE_HAPTIC_TAP = 0,
    NIXIE_HAPTIC_SWITCH = 1,
    NIXIE_HAPTIC_SLOT = 2,
    NIXIE_HAPTIC_ALARM = 3,
} nixie_haptic_effect_t;

void nixie_haptics_init(void);
void nixie_haptics_play(nixie_haptic_effect_t effect);
void nixie_haptics_deinit(void);

#ifdef __cplusplus
}
#endif
