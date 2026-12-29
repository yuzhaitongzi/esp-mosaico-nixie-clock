// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NIXIE_THEME_R1999 = 0,   /* Reverse: 1999 Art-Deco astrolabe & diamond starburst */
    NIXIE_THEME_STEINS = 1,  /* Steins;Gate Divergence Meter (IN-14, decimal bulb) */
    NIXIE_THEME_CLASSIC = 2, /* Minimalist Bauhaus pure AMOLED */
    NIXIE_THEME_COUNT
} nixie_theme_t;

typedef enum {
    NIXIE_LAYOUT_CONSOLE = 0, /* 4-in-a-row Golden Rectangle (phi=1.618) with reflection */
    NIXIE_LAYOUT_MATRIX = 1,  /* 2x2 stacked HH/MM precision matrix */
    NIXIE_LAYOUT_COUNT
} nixie_layout_t;

typedef enum {
    NIXIE_FONT_R1999 = 0,  /* Slender Art-Deco wire numerals */
    NIXIE_FONT_STEINS = 1, /* Authentic Soviet IN-14 (upside-down-2 '5', pure stem '1') */
    NIXIE_FONT_IN18 = 2,   /* Classic balanced Soviet IN-18 */
    NIXIE_FONT_COUNT
} nixie_font_t;

typedef struct {
    nixie_theme_t theme;
    nixie_layout_t layout;
    nixie_font_t font;
    bool mercury_glow;
    bool flicker;
} nixie_style_t;

typedef struct nixie_renderer *nixie_renderer_t;

/** Create the 480x480 Nixie clock canvas renderer and attach it to canvas_bind. */
esp_gsp_err_t nixie_renderer_create(esp_gsp_handle_t ui,
                                    uint16_t canvas_bind,
                                    const nixie_style_t *initial_style,
                                    nixie_renderer_t *out_renderer);

/** Destroy the renderer and release all PSRAM/heap buffers. */
void nixie_renderer_destroy(nixie_renderer_t *renderer);

/** Apply a new visual style (invalidates sprite cache and rebuilds incrementally). */
void nixie_renderer_set_style(nixie_renderer_t renderer, const nixie_style_t *style);

/** Trigger the classic 4-tube anti-poisoning slot-machine cascade animation. */
void nixie_renderer_trigger_slot(nixie_renderer_t renderer);

/** Trigger a Steins;Gate Divergence Meter worldline jump (D.DDD format with
 * left-to-right staggered lock-in and glowing decimal point after digit 0). */
void nixie_renderer_trigger_worldline(nixie_renderer_t renderer,
                                      const uint8_t digits[4],
                                      uint32_t hold_ms);

/** Query whether a worldline divergence animation is currently active. */
bool nixie_renderer_is_worldline_active(nixie_renderer_t renderer);

/** Configure optional Pomodoro progress indicator rendered on the clock face. */
void nixie_renderer_set_pomodoro_visual(nixie_renderer_t renderer,
                                        bool active,
                                        bool paused,
                                        bool finished,
                                        float progress_0_to_1);

/** Advance animations, bake one cached digit if needed, and composite frame.
 * Pass render_visible=false when the clock page is off-screen to avoid SPI work. */
void nixie_renderer_tick(nixie_renderer_t renderer,
                         uint32_t now_ms,
                         uint8_t left_val,
                         uint8_t right_val,
                         float sec_float,
                         bool render_visible,
                         bool force_redraw);

/** Return the dynamic theme accent color (RGB888) for harmonizing menu pages. */
uint32_t nixie_theme_accent_rgb888(nixie_theme_t theme);

#ifdef __cplusplus
}
#endif
