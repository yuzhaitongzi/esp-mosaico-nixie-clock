// SPDX-License-Identifier: Apache-2.0

#include "nixie_renderer.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define NX_ALLOC(sz) heap_caps_malloc((sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define NX_CALLOC(n, sz) heap_caps_calloc((n), (sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
#define NX_ALLOC(sz) malloc(sz)
#define NX_CALLOC(n, sz) calloc((n), (sz))
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define NX_W 480U
#define NX_H 480U
#define NX_PIXELS (NX_W * NX_H)

/* Maximum single-tube sprite dimensions (matrix: 148x200 + 16px pad each side). */
#define NX_MAX_SPRITE_W 180U
#define NX_MAX_SPRITE_H 232U
#define NX_MAX_SPRITE_PIXELS (NX_MAX_SPRITE_W * NX_MAX_SPRITE_H)
#define NX_SPRITE_PAD 14

/* Maximum polyline segments per digit path (stored in instance scratch buffer). */
#define NX_MAX_SEGS 128U

static const uint8_t NX_BAYER4[4][4] = {
    {  0,  8,  2, 10 },
    { 12,  4, 14,  6 },
    {  3, 11,  1,  9 },
    { 15,  7, 13,  5 },
};

/* Authentic Soviet IN-18 / IN-14 cathode stacking order (back -> front). */
static const uint8_t NX_STACK_ORDER[10] = { 3, 8, 9, 4, 0, 5, 7, 2, 6, 1 };

typedef struct {
    float amb_r, amb_g, amb_b;
    float outer_r, outer_g, outer_b;
    float mid_r, mid_g, mid_b;
    float inner_r, inner_g, inner_b;
    float core_r, core_g, core_b;
    float bounce_r, bounce_g, bounce_b;
    float line_r, line_g, line_b, line_a;
} nx_palette_t;

static const nx_palette_t NX_PALETTES[NIXIE_THEME_COUNT] = {
    [NIXIE_THEME_R1999] = {
        255.0f,  92.0f, 16.0f,
        255.0f,  77.0f,  0.0f,
        255.0f, 130.0f, 28.0f,
        255.0f, 209.0f, 110.0f,
        255.0f, 249.0f, 232.0f,
        255.0f, 148.0f, 56.0f,
        214.0f, 174.0f, 102.0f, 0.30f,
    },
    [NIXIE_THEME_STEINS] = {
        255.0f,  58.0f,  6.0f,
        232.0f,  44.0f,  0.0f,
        255.0f,  93.0f, 14.0f,
        255.0f, 170.0f, 59.0f,
        255.0f, 244.0f, 214.0f,
        255.0f, 104.0f, 28.0f,
        185.0f, 132.0f, 78.0f, 0.24f,
    },
    [NIXIE_THEME_CLASSIC] = {
        255.0f,  72.0f, 10.0f,
        255.0f,  60.0f,  0.0f,
        255.0f, 112.0f, 24.0f,
        255.0f, 184.0f, 77.0f,
        255.0f, 247.0f, 222.0f,
        255.0f, 115.0f, 38.0f,
        255.0f, 150.0f, 80.0f, 0.18f,
    },
};

typedef struct {
    float aspect;
    float stroke_mul;
} nx_font_meta_t;

static const nx_font_meta_t NX_FONT_META[NIXIE_FONT_COUNT] = {
    [NIXIE_FONT_R1999]  = { 0.54f, 0.90f },
    [NIXIE_FONT_STEINS] = { 0.55f, 0.94f },
    [NIXIE_FONT_IN18]   = { 0.60f, 1.00f },
};

typedef struct {
    float x0, y0, x1, y1;
} nx_seg_t;

typedef struct {
    uint8_t current;
    uint8_t prev;
    float fade;
    bool slot_active;
    uint8_t slot_steps;
    float slot_timer;
} nx_tube_state_t;

typedef struct {
    int tw;
    int th;
    int base_h;
    int sprite_w;
    int sprite_h;
    int tube_x[4];
    int tube_y[4];
    int deck_y;
    int colon_cy;
    int colon_bottom_y;
    int mid_y;
} nx_geom_t;

struct nixie_renderer {
    esp_gsp_handle_t ui;
    uint16_t canvas_bind;
    nixie_style_t style;
    nx_geom_t geom;

    uint16_t *frame;
    uint16_t *backdrop;
    uint16_t *sprites[10];
    bool sprite_valid[10];
    bool backdrop_valid;

    /* Scratch buffers in PSRAM reused during single-digit sprite baking. */
    float *hdr_r;
    float *hdr_g;
    float *hdr_b;
    float *mask_a;
    float *mask_b;
    float *mask_c;
    nx_seg_t segs[NX_MAX_SEGS];
    uint32_t seg_count;

    nx_tube_state_t tubes[4];
    bool worldline_active;
    uint8_t worldline_digits[4];
    float worldline_hold_sec;

    bool pomo_active;
    bool pomo_paused;
    bool pomo_finished;
    float pomo_progress;

    uint32_t last_tick_ms;
    uint32_t last_frame_ms;
};

static inline float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float smoothstepf(float e0, float e1, float x)
{
    const float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline uint16_t pack_rgb565(float r, float g, float b)
{
    const uint32_t ri = (uint32_t)clampf(r, 0.0f, 255.0f);
    const uint32_t gi = (uint32_t)clampf(g, 0.0f, 255.0f);
    const uint32_t bi = (uint32_t)clampf(b, 0.0f, 255.0f);
    return (uint16_t)(((ri & 0xF8U) << 8) | ((gi & 0xFCU) << 3) | (bi >> 3));
}

static inline uint16_t pack_dithered(float r, float g, float b, unsigned x, unsigned y)
{
    /* Preserve true OLED pitch black (0x0000): never dither dark-floor pixels. */
    const float peak = (r > g) ? (r > b ? r : b) : (g > b ? g : b);
    if (peak < 2.6f) {
        return 0x0000U;
    }
    const float d_scale = smoothstepf(2.6f, 14.0f, peak);
    const float d = (float)NX_BAYER4[y & 3U][x & 3U] * d_scale;
    return pack_rgb565(r + d * 0.42f, g + d * 0.21f, b + d * 0.42f);
}

static inline void unpack_rgb565(uint16_t c, uint32_t *r, uint32_t *g, uint32_t *b)
{
    const uint32_t r5 = (c >> 11) & 31U;
    const uint32_t g6 = (c >> 5) & 63U;
    const uint32_t b5 = c & 31U;
    *r = (r5 << 3) | (r5 >> 2);
    *g = (g6 << 2) | (g6 >> 4);
    *b = (b5 << 3) | (b5 >> 2);
}

static inline uint16_t blend_rgb565_alpha(uint16_t bg, float fr, float fg, float fb, float a)
{
    if (a <= 0.002f) return bg;
    if (a >= 0.998f) return pack_rgb565(fr, fg, fb);
    uint32_t br, bgc, bb;
    unpack_rgb565(bg, &br, &bgc, &bb);
    const float inv = 1.0f - a;
    return pack_rgb565((float)br * inv + fr * a,
                       (float)bgc * inv + fg * a,
                       (float)bb * inv + fb * a);
}

static inline uint16_t add_rgb565_scaled(uint16_t dst, uint16_t src, uint32_t scale_q8)
{
    if (src == 0U || scale_q8 == 0U) return dst;
    uint32_t dr, dg, db, sr, sg, sb;
    unpack_rgb565(dst, &dr, &dg, &db);
    unpack_rgb565(src, &sr, &sg, &sb);
    sr = (sr * scale_q8) >> 8;
    sg = (sg * scale_q8) >> 8;
    sb = (sb * scale_q8) >> 8;
    /* Screen-like bright saturation avoids ugly hard RGB565 clipping. */
    uint32_t nr = dr + sr;
    uint32_t ng = dg + sg;
    uint32_t nb = db + sb;
    if (nr > 255U) nr = 255U;
    if (ng > 255U) ng = 255U;
    if (nb > 255U) nb = 255U;
    return (uint16_t)(((nr & 0xF8U) << 8) | ((ng & 0xFCU) << 3) | (nb >> 3));
}

static inline uint16_t lerp_rgb565(uint16_t a, uint16_t b, uint32_t t_q8)
{
    if (t_q8 == 0U) return a;
    if (t_q8 >= 256U) return b;
    uint32_t ar, ag, ab, br, bg, bb;
    unpack_rgb565(a, &ar, &ag, &ab);
    unpack_rgb565(b, &br, &bg, &bb);
    const uint32_t inv = 256U - t_q8;
    const uint32_t nr = (ar * inv + br * t_q8) >> 8;
    const uint32_t ng = (ag * inv + bg * t_q8) >> 8;
    const uint32_t nb = (ab * inv + bb * t_q8) >> 8;
    return (uint16_t)(((nr & 0xF8U) << 8) | ((ng & 0xFCU) << 3) | (nb >> 3));
}

/* ---------- Polyline & Bezier Path Builder ---------- */

static void seg_add(struct nixie_renderer *r, float x0, float y0, float x1, float y1)
{
    if (r->seg_count >= NX_MAX_SEGS) return;
    r->segs[r->seg_count++] = (nx_seg_t){ x0, y0, x1, y1 };
}

static void seg_cubic(struct nixie_renderer *r,
                      float x0, float y0, float x1, float y1,
                      float x2, float y2, float x3, float y3, int steps)
{
    float px = x0;
    float py = y0;
    for (int i = 1; i <= steps; ++i) {
        const float t = (float)i / (float)steps;
        const float u = 1.0f - t;
        const float b0 = u * u * u;
        const float b1 = 3.0f * u * u * t;
        const float b2 = 3.0f * u * t * t;
        const float b3 = t * t * t;
        const float nx = b0 * x0 + b1 * x1 + b2 * x2 + b3 * x3;
        const float ny = b0 * y0 + b1 * y1 + b2 * y2 + b3 * y3;
        seg_add(r, px, py, nx, ny);
        px = nx;
        py = ny;
    }
}

static void seg_quad(struct nixie_renderer *r,
                     float x0, float y0, float x1, float y1,
                     float x2, float y2, int steps)
{
    float px = x0;
    float py = y0;
    for (int i = 1; i <= steps; ++i) {
        const float t = (float)i / (float)steps;
        const float u = 1.0f - t;
        const float nx = u * u * x0 + 2.0f * u * t * x1 + t * t * x2;
        const float ny = u * u * y0 + 2.0f * u * t * y1 + t * t * y2;
        seg_add(r, px, py, nx, ny);
        px = nx;
        py = ny;
    }
}

/* Build polyline segments for any digit 0..9 in any of the 3 curated Nixie fonts. */
static void build_digit_segments(struct nixie_renderer *r,
                                 nixie_font_t font, uint8_t digit,
                                 float cx, float cy, float hw, float hh,
                                 bool include_leads)
{
    r->seg_count = 0;
#define NX_X(v) (cx + (v) * hw)
#define NX_Y(v) (cy + (v) * hh)
#define CUBIC(a,b,c,d,e,f,g,h,n) seg_cubic(r, NX_X(a), NX_Y(b), NX_X(c), NX_Y(d), NX_X(e), NX_Y(f), NX_X(g), NX_Y(h), (n))
#define QUAD(a,b,c,d,e,f,n)      seg_quad(r, NX_X(a), NX_Y(b), NX_X(c), NX_Y(d), NX_X(e), NX_Y(f), (n))
#define LINE(a,b,c,d)            seg_add(r, NX_X(a), NX_Y(b), NX_X(c), NX_Y(d))

    if (font == NIXIE_FONT_STEINS) {
        switch (digit) {
        case 0:
            CUBIC( 0.00f, -0.98f,  0.86f, -0.98f,  0.94f, -0.62f,  0.94f,  0.00f, 10);
            CUBIC( 0.94f,  0.00f,  0.94f,  0.62f,  0.86f,  0.98f,  0.00f,  0.98f, 10);
            CUBIC( 0.00f,  0.98f, -0.86f,  0.98f, -0.94f,  0.62f, -0.94f,  0.00f, 10);
            CUBIC(-0.94f,  0.00f, -0.94f, -0.62f, -0.86f, -0.98f,  0.00f, -0.98f, 10);
            break;
        case 1:
            LINE(-0.34f, -0.68f,  0.10f, -0.98f);
            LINE( 0.10f, -0.98f,  0.10f,  0.98f);
            break;
        case 2:
            CUBIC(-0.88f, -0.44f, -0.88f, -0.86f, -0.46f, -0.98f,  0.02f, -0.98f, 9);
            CUBIC( 0.02f, -0.98f,  0.60f, -0.98f,  0.92f, -0.74f,  0.92f, -0.40f, 9);
            CUBIC( 0.92f, -0.40f,  0.92f, -0.08f,  0.46f,  0.18f, -0.90f,  0.96f, 12);
            LINE(-0.90f, 0.96f, 0.92f, 0.96f);
            break;
        case 3:
            LINE(-0.82f, -0.96f,  0.86f, -0.96f);
            LINE( 0.86f, -0.96f, -0.04f, -0.14f);
            CUBIC(-0.04f, -0.14f,  0.66f, -0.14f,  0.94f,  0.08f,  0.94f,  0.42f, 10);
            CUBIC( 0.94f,  0.42f,  0.94f,  0.78f,  0.56f,  0.98f, -0.04f,  0.98f, 10);
            CUBIC(-0.04f,  0.98f, -0.56f,  0.98f, -0.88f,  0.80f, -0.92f,  0.54f, 8);
            break;
        case 4:
            LINE( 0.46f,  0.98f,  0.46f, -0.96f);
            LINE( 0.46f, -0.96f, -0.96f,  0.36f);
            LINE(-0.96f,  0.36f,  0.94f,  0.36f);
            break;
        case 5:
            /* Authentic Soviet IN-14 vertically flipped '2' used as '5'. */
            CUBIC(-0.88f,  0.44f, -0.88f,  0.86f, -0.46f,  0.98f,  0.02f,  0.98f, 9);
            CUBIC( 0.02f,  0.98f,  0.60f,  0.98f,  0.92f,  0.74f,  0.92f,  0.40f, 9);
            CUBIC( 0.92f,  0.40f,  0.92f,  0.08f,  0.46f, -0.18f, -0.90f, -0.96f, 12);
            LINE(-0.90f, -0.96f, 0.92f, -0.96f);
            break;
        case 6:
            CUBIC( 0.46f, -0.98f, -0.34f, -0.52f, -0.94f, -0.06f, -0.94f,  0.36f, 12);
            CUBIC(-0.94f,  0.36f, -0.94f,  0.76f, -0.54f,  0.98f,  0.02f,  0.98f, 10);
            CUBIC( 0.02f,  0.98f,  0.60f,  0.98f,  0.94f,  0.74f,  0.94f,  0.36f, 10);
            CUBIC( 0.94f,  0.36f,  0.94f, -0.02f,  0.56f, -0.22f,  0.02f, -0.22f, 9);
            CUBIC( 0.02f, -0.22f, -0.48f, -0.22f, -0.82f, -0.02f, -0.92f,  0.24f, 8);
            break;
        case 7:
            LINE(-0.90f, -0.96f, 0.92f, -0.96f);
            CUBIC( 0.92f, -0.96f,  0.56f, -0.46f,  0.04f,  0.22f, -0.26f,  0.98f, 12);
            break;
        case 8:
            CUBIC( 0.00f, -0.06f,  0.64f, -0.06f,  0.84f, -0.26f,  0.84f, -0.52f, 8);
            CUBIC( 0.84f, -0.52f,  0.84f, -0.80f,  0.50f, -0.98f,  0.00f, -0.98f, 8);
            CUBIC( 0.00f, -0.98f, -0.50f, -0.98f, -0.84f, -0.80f, -0.84f, -0.52f, 8);
            CUBIC(-0.84f, -0.52f, -0.84f, -0.26f, -0.64f, -0.06f,  0.00f, -0.06f, 8);
            CUBIC( 0.00f, -0.06f,  0.72f, -0.06f,  0.94f,  0.16f,  0.94f,  0.46f, 8);
            CUBIC( 0.94f,  0.46f,  0.94f,  0.78f,  0.58f,  0.98f,  0.00f,  0.98f, 8);
            CUBIC( 0.00f,  0.98f, -0.58f,  0.98f, -0.94f,  0.78f, -0.94f,  0.46f, 8);
            CUBIC(-0.94f,  0.46f, -0.94f,  0.16f, -0.72f, -0.06f,  0.00f, -0.06f, 8);
            break;
        case 9:
            CUBIC(-0.46f,  0.98f,  0.34f,  0.52f,  0.94f,  0.06f,  0.94f, -0.36f, 12);
            CUBIC( 0.94f, -0.36f,  0.94f, -0.76f,  0.54f, -0.98f, -0.02f, -0.98f, 10);
            CUBIC(-0.02f, -0.98f, -0.60f, -0.98f, -0.94f, -0.74f, -0.94f, -0.36f, 10);
            CUBIC(-0.94f, -0.36f, -0.94f,  0.02f, -0.56f,  0.22f, -0.02f,  0.22f, 9);
            CUBIC(-0.02f,  0.22f,  0.48f,  0.22f,  0.82f,  0.02f,  0.92f, -0.24f, 8);
            break;
        default: break;
        }
    } else if (font == NIXIE_FONT_R1999) {
        switch (digit) {
        case 0:
            CUBIC( 0.00f, -0.99f,  0.68f, -0.99f,  0.92f, -0.56f,  0.92f,  0.00f, 10);
            CUBIC( 0.92f,  0.00f,  0.92f,  0.56f,  0.68f,  0.99f,  0.00f,  0.99f, 10);
            CUBIC( 0.00f,  0.99f, -0.68f,  0.99f, -0.92f,  0.56f, -0.92f,  0.00f, 10);
            CUBIC(-0.92f,  0.00f, -0.92f, -0.56f, -0.68f, -0.99f,  0.00f, -0.99f, 10);
            break;
        case 1:
            QUAD(-0.42f, -0.64f, -0.08f, -0.72f, 0.10f, -0.98f, 6);
            LINE( 0.10f, -0.98f,  0.10f,  0.96f);
            LINE(-0.36f,  0.96f,  0.52f,  0.96f);
            break;
        case 2:
            CUBIC(-0.84f, -0.46f, -0.82f, -0.86f, -0.44f, -0.99f,  0.02f, -0.99f, 9);
            CUBIC( 0.02f, -0.99f,  0.56f, -0.99f,  0.88f, -0.76f,  0.88f, -0.44f, 9);
            CUBIC( 0.88f, -0.44f,  0.88f, -0.04f,  0.24f,  0.28f, -0.88f,  0.96f, 12);
            LINE(-0.88f, 0.96f, 0.90f, 0.96f);
            LINE( 0.90f, 0.96f, 0.90f, 0.80f);
            break;
        case 3:
            CUBIC(-0.78f, -0.64f, -0.72f, -0.92f, -0.36f, -0.99f,  0.02f, -0.99f, 8);
            CUBIC( 0.02f, -0.99f,  0.50f, -0.99f,  0.80f, -0.80f,  0.80f, -0.54f, 8);
            CUBIC( 0.80f, -0.54f,  0.80f, -0.28f,  0.48f, -0.16f, -0.12f, -0.16f, 8);
            CUBIC(-0.12f, -0.16f,  0.58f, -0.16f,  0.94f,  0.06f,  0.94f,  0.44f, 10);
            CUBIC( 0.94f,  0.44f,  0.94f,  0.80f,  0.54f,  0.99f, -0.04f,  0.99f, 10);
            CUBIC(-0.04f,  0.99f, -0.54f,  0.99f, -0.86f,  0.82f, -0.92f,  0.56f, 8);
            break;
        case 4:
            LINE( 0.44f,  0.98f,  0.44f, -0.98f);
            LINE( 0.44f, -0.98f, -0.94f,  0.42f);
            LINE(-0.94f,  0.42f,  0.92f,  0.42f);
            break;
        case 5:
            LINE( 0.78f, -0.96f, -0.64f, -0.96f);
            LINE(-0.64f, -0.96f, -0.78f, -0.18f);
            CUBIC(-0.78f, -0.18f, -0.46f, -0.32f, -0.08f, -0.34f,  0.16f, -0.32f, 8);
            CUBIC( 0.16f, -0.32f,  0.68f, -0.26f,  0.94f,  0.02f,  0.94f,  0.38f, 10);
            CUBIC( 0.94f,  0.38f,  0.94f,  0.78f,  0.54f,  0.99f, -0.04f,  0.99f, 10);
            CUBIC(-0.04f,  0.99f, -0.56f,  0.99f, -0.88f,  0.80f, -0.92f,  0.56f, 8);
            break;
        case 6:
            CUBIC( 0.52f, -0.98f, -0.48f, -0.86f, -0.92f, -0.26f, -0.92f,  0.34f, 12);
            CUBIC(-0.92f,  0.34f, -0.92f,  0.78f, -0.52f,  0.99f,  0.02f,  0.99f, 10);
            CUBIC( 0.02f,  0.99f,  0.60f,  0.99f,  0.92f,  0.74f,  0.92f,  0.36f, 10);
            CUBIC( 0.92f,  0.36f,  0.92f, -0.02f,  0.54f, -0.20f,  0.02f, -0.20f, 9);
            CUBIC( 0.02f, -0.20f, -0.46f, -0.20f, -0.80f,  0.00f, -0.90f,  0.24f, 8);
            break;
        case 7:
            LINE(-0.88f, -0.76f, -0.88f, -0.96f);
            LINE(-0.88f, -0.96f,  0.92f, -0.96f);
            CUBIC( 0.92f, -0.96f,  0.60f, -0.42f,  0.04f,  0.20f, -0.28f,  0.98f, 12);
            break;
        case 8:
            CUBIC( 0.00f, -0.18f,  0.56f, -0.18f,  0.76f, -0.34f,  0.76f, -0.58f, 8);
            CUBIC( 0.76f, -0.58f,  0.76f, -0.82f,  0.46f, -0.99f,  0.00f, -0.99f, 8);
            CUBIC( 0.00f, -0.99f, -0.46f, -0.99f, -0.76f, -0.82f, -0.76f, -0.58f, 8);
            CUBIC(-0.76f, -0.58f, -0.76f, -0.34f, -0.56f, -0.18f,  0.00f, -0.18f, 8);
            CUBIC( 0.00f, -0.18f,  0.68f, -0.18f,  0.94f,  0.06f,  0.94f,  0.42f, 8);
            CUBIC( 0.94f,  0.42f,  0.94f,  0.78f,  0.56f,  0.99f,  0.00f,  0.99f, 8);
            CUBIC( 0.00f,  0.99f, -0.56f,  0.99f, -0.94f,  0.78f, -0.94f,  0.42f, 8);
            CUBIC(-0.94f,  0.42f, -0.94f,  0.06f, -0.68f, -0.18f,  0.00f, -0.18f, 8);
            break;
        case 9:
            CUBIC(-0.52f,  0.98f,  0.48f,  0.86f,  0.92f,  0.26f,  0.92f, -0.34f, 12);
            CUBIC( 0.92f, -0.34f,  0.92f, -0.78f,  0.52f, -0.99f, -0.02f, -0.99f, 10);
            CUBIC(-0.02f, -0.99f, -0.60f, -0.99f, -0.92f, -0.74f, -0.92f, -0.36f, 10);
            CUBIC(-0.92f, -0.36f, -0.92f,  0.02f, -0.54f,  0.20f, -0.02f,  0.20f, 9);
            CUBIC(-0.02f,  0.20f,  0.46f,  0.20f,  0.80f,  0.00f,  0.90f, -0.24f, 8);
            break;
        default: break;
        }
    } else {
        /* Classic Soviet IN-18 */
        switch (digit) {
        case 0:
            CUBIC( 0.00f, -0.98f,  0.84f, -0.98f,  0.94f, -0.58f,  0.94f,  0.00f, 10);
            CUBIC( 0.94f,  0.00f,  0.94f,  0.58f,  0.84f,  0.98f,  0.00f,  0.98f, 10);
            CUBIC( 0.00f,  0.98f, -0.84f,  0.98f, -0.94f,  0.58f, -0.94f,  0.00f, 10);
            CUBIC(-0.94f,  0.00f, -0.94f, -0.58f, -0.84f, -0.98f,  0.00f, -0.98f, 10);
            break;
        case 1:
            LINE(-0.38f, -0.66f,  0.08f, -0.98f);
            LINE( 0.08f, -0.98f,  0.08f,  0.96f);
            LINE(-0.42f,  0.96f,  0.54f,  0.96f);
            break;
        case 2:
            CUBIC(-0.88f, -0.46f, -0.88f, -0.86f, -0.44f, -0.98f,  0.04f, -0.98f, 9);
            CUBIC( 0.04f, -0.98f,  0.62f, -0.98f,  0.92f, -0.74f,  0.92f, -0.42f, 9);
            CUBIC( 0.92f, -0.42f,  0.92f, -0.06f,  0.36f,  0.20f, -0.90f,  0.96f, 12);
            LINE(-0.90f, 0.96f, 0.94f, 0.96f);
            break;
        case 3:
            LINE(-0.84f, -0.96f,  0.86f, -0.96f);
            LINE( 0.86f, -0.96f, -0.04f, -0.14f);
            CUBIC(-0.04f, -0.14f,  0.66f, -0.14f,  0.94f,  0.08f,  0.94f,  0.42f, 10);
            CUBIC( 0.94f,  0.42f,  0.94f,  0.78f,  0.56f,  0.98f, -0.04f,  0.98f, 10);
            CUBIC(-0.04f,  0.98f, -0.56f,  0.98f, -0.88f,  0.80f, -0.92f,  0.54f, 8);
            break;
        case 4:
            LINE( 0.44f,  0.98f,  0.44f, -0.96f);
            LINE( 0.44f, -0.96f, -0.96f,  0.34f);
            LINE(-0.96f,  0.34f,  0.94f,  0.34f);
            break;
        case 5:
            LINE( 0.80f, -0.96f, -0.66f, -0.96f);
            LINE(-0.66f, -0.96f, -0.80f, -0.12f);
            CUBIC(-0.80f, -0.12f, -0.48f, -0.26f, -0.08f, -0.28f,  0.18f, -0.26f, 8);
            CUBIC( 0.18f, -0.26f,  0.70f, -0.20f,  0.94f,  0.06f,  0.94f,  0.38f, 10);
            CUBIC( 0.94f,  0.38f,  0.94f,  0.78f,  0.54f,  0.98f, -0.04f,  0.98f, 10);
            CUBIC(-0.04f,  0.98f, -0.56f,  0.98f, -0.88f,  0.80f, -0.92f,  0.54f, 8);
            break;
        case 6:
            CUBIC( 0.50f, -0.98f, -0.46f, -0.86f, -0.94f, -0.30f, -0.94f,  0.32f, 12);
            CUBIC(-0.94f,  0.32f, -0.94f,  0.76f, -0.54f,  0.98f,  0.02f,  0.98f, 10);
            CUBIC( 0.02f,  0.98f,  0.62f,  0.98f,  0.94f,  0.74f,  0.94f,  0.36f, 10);
            CUBIC( 0.94f,  0.36f,  0.94f, -0.02f,  0.54f, -0.22f,  0.02f, -0.22f, 9);
            CUBIC( 0.02f, -0.22f, -0.46f, -0.22f, -0.80f, -0.04f, -0.92f,  0.20f, 8);
            break;
        case 7:
            LINE(-0.88f, -0.74f, -0.88f, -0.96f);
            LINE(-0.88f, -0.96f,  0.92f, -0.96f);
            CUBIC( 0.92f, -0.96f,  0.62f, -0.50f,  0.06f,  0.20f, -0.26f,  0.98f, 12);
            break;
        case 8:
            CUBIC( 0.00f, -0.08f,  0.64f, -0.08f,  0.84f, -0.28f,  0.84f, -0.54f, 8);
            CUBIC( 0.84f, -0.54f,  0.84f, -0.80f,  0.50f, -0.98f,  0.00f, -0.98f, 8);
            CUBIC( 0.00f, -0.98f, -0.50f, -0.98f, -0.84f, -0.80f, -0.84f, -0.54f, 8);
            CUBIC(-0.84f, -0.54f, -0.84f, -0.28f, -0.64f, -0.08f,  0.00f, -0.08f, 8);
            CUBIC( 0.00f, -0.08f,  0.72f, -0.08f,  0.94f,  0.14f,  0.94f,  0.44f, 8);
            CUBIC( 0.94f,  0.44f,  0.94f,  0.78f,  0.58f,  0.98f,  0.00f,  0.98f, 8);
            CUBIC( 0.00f,  0.98f, -0.58f,  0.98f, -0.94f,  0.78f, -0.94f,  0.44f, 8);
            CUBIC(-0.94f,  0.44f, -0.94f,  0.14f, -0.72f, -0.08f,  0.00f, -0.08f, 8);
            break;
        case 9:
            CUBIC(-0.50f,  0.98f,  0.46f,  0.86f,  0.94f,  0.30f,  0.94f, -0.32f, 12);
            CUBIC( 0.94f, -0.32f,  0.94f, -0.76f,  0.54f, -0.98f, -0.02f, -0.98f, 10);
            CUBIC(-0.02f, -0.98f, -0.62f, -0.98f, -0.94f, -0.74f, -0.94f, -0.36f, 10);
            CUBIC(-0.94f, -0.36f, -0.94f,  0.02f, -0.54f,  0.22f, -0.02f,  0.22f, 9);
            CUBIC(-0.02f,  0.22f,  0.46f,  0.22f,  0.80f,  0.04f,  0.92f, -0.20f, 8);
            break;
        default: break;
        }
    }

    if (include_leads) {
        switch (digit) {
        case 0: LINE(-0.26f, 0.98f, -0.26f, 1.24f); LINE(0.26f, 0.98f, 0.26f, 1.24f); break;
        case 1: LINE( 0.10f, 0.98f,  0.10f, 1.24f); break;
        case 2: LINE(-0.46f, 0.98f, -0.46f, 1.24f); LINE(0.46f, 0.98f, 0.46f, 1.24f); break;
        case 3: LINE(-0.04f, 0.98f, -0.04f, 1.24f); break;
        case 4: LINE( 0.44f, 0.98f,  0.44f, 1.24f); break;
        case 5: LINE(-0.04f, 0.98f, -0.04f, 1.24f); break;
        case 6: LINE( 0.02f, 0.98f,  0.02f, 1.24f); break;
        case 7: LINE(-0.26f, 0.98f, -0.26f, 1.24f); break;
        case 8: LINE(-0.22f, 0.98f, -0.22f, 1.24f); LINE(0.22f, 0.98f, 0.22f, 1.24f); break;
        case 9: LINE(-0.46f, 0.98f, -0.46f, 1.24f); break;
        default: break;
        }
    }

#undef NX_X
#undef NX_Y
#undef CUBIC
#undef QUAD
#undef LINE
}

/* Rasterize current polyline segments into a float intensity mask (0..1). */
static void rasterize_segments_to_mask(const struct nixie_renderer *r,
                                       float *mask, int w, int h,
                                       float half_width, float softness)
{
    const float max_r = half_width + softness + 1.0f;
    for (uint32_t i = 0; i < r->seg_count; ++i) {
        const nx_seg_t s = r->segs[i];
        const float dx = s.x1 - s.x0;
        const float dy = s.y1 - s.y0;
        const float len2 = dx * dx + dy * dy;
        const float inv_len2 = len2 > 1e-5f ? (1.0f / len2) : 0.0f;

        int min_x = (int)floorf((s.x0 < s.x1 ? s.x0 : s.x1) - max_r);
        int max_x = (int)ceilf((s.x0 > s.x1 ? s.x0 : s.x1) + max_r);
        int min_y = (int)floorf((s.y0 < s.y1 ? s.y0 : s.y1) - max_r);
        int max_y = (int)ceilf((s.y0 > s.y1 ? s.y0 : s.y1) + max_r);
        if (min_x < 0) min_x = 0;
        if (min_y < 0) min_y = 0;
        if (max_x >= w) max_x = w - 1;
        if (max_y >= h) max_y = h - 1;

        for (int py = min_y; py <= max_y; ++py) {
            const float fy = (float)py + 0.5f;
            float *row = mask + py * w;
            for (int px = min_x; px <= max_x; ++px) {
                const float fx = (float)px + 0.5f;
                float t = ((fx - s.x0) * dx + (fy - s.y0) * dy) * inv_len2;
                t = clampf(t, 0.0f, 1.0f);
                const float qx = s.x0 + dx * t - fx;
                const float qy = s.y0 + dy * t - fy;
                const float dist = sqrtf(qx * qx + qy * qy);
                if (dist < half_width + softness) {
                    const float cov = 1.0f - smoothstepf(half_width - 0.35f, half_width + softness, dist);
                    if (cov > row[px]) {
                        row[px] = cov;
                    }
                }
            }
        }
    }
}

/* Fast O(1)-per-pixel separable box blur (2 passes approximate smooth Gaussian). */
static void blur_separable(const float *src, float *tmp, float *dst, int w, int h, int radius)
{
    if (radius <= 0) {
        memcpy(dst, src, (size_t)(w * h) * sizeof(float));
        return;
    }
    const float inv = 1.0f / (float)(2 * radius + 1);
    /* Horizontal pass */
    for (int y = 0; y < h; ++y) {
        const float *srow = src + y * w;
        float *trow = tmp + y * w;
        float acc = 0.0f;
        for (int k = -radius; k <= radius; ++k) {
            int xk = k < 0 ? 0 : (k >= w ? w - 1 : k);
            acc += srow[xk];
        }
        trow[0] = acc * inv;
        for (int x = 1; x < w; ++x) {
            int x_sub = x - radius - 1;
            int x_add = x + radius;
            if (x_sub < 0) x_sub = 0;
            if (x_add >= w) x_add = w - 1;
            acc += srow[x_add] - srow[x_sub];
            trow[x] = acc * inv;
        }
    }
    /* Vertical pass */
    for (int x = 0; x < w; ++x) {
        float acc = 0.0f;
        for (int k = -radius; k <= radius; ++k) {
            int yk = k < 0 ? 0 : (k >= h ? h - 1 : k);
            acc += tmp[yk * w + x];
        }
        dst[x] = acc * inv;
        for (int y = 1; y < h; ++y) {
            int y_sub = y - radius - 1;
            int y_add = y + radius;
            if (y_sub < 0) y_sub = 0;
            if (y_add >= h) y_add = h - 1;
            acc += tmp[y_add * w + x] - tmp[y_sub * w + x];
            dst[y * w + x] = acc * inv;
        }
    }
}

/* Signed distance to our locked vintage soft-arched borosilicate glass envelope.
 * Negative inside, positive outside. */
static float soft_dome_sdf(float px, float py, float x, float y, float w, float h)
{
    const float cx = x + w * 0.5f;
    const float half_w = w * 0.5f;
    const float dx = fabsf(px - cx);
    const float sh = (w * 0.28f < h * 0.21f) ? (w * 0.28f) : (h * 0.21f);
    const float bottom = y + h;

    /* Below shoulder: crisp straight vertical cylinder walls. */
    if (py >= y + sh) {
        const float d_side = dx - half_w;
        const float d_bot = py - bottom;
        if (d_side <= 0.0f && d_bot <= 0.0f) {
            return d_side > d_bot ? d_side : d_bot;
        }
        const float ox = d_side > 0.0f ? d_side : 0.0f;
        const float oy = d_bot > 0.0f ? d_bot : 0.0f;
        return sqrtf(ox * ox + oy * oy);
    }

    /* Above shoulder: smooth elliptical arch crown (no bulbous dome, no nipple). */
    const float rx = half_w;
    const float ry = sh;
    const float ey = (y + sh) - py;
    const float nx = dx / rx;
    const float ny = ey / ry;
    const float r = sqrtf(nx * nx + ny * ny);
    if (r < 1e-5f) return -ry;
    /* Gradient-normalized elliptical SDF approximation. */
    const float gx = nx / rx;
    const float gy = ny / ry;
    const float glen = sqrtf(gx * gx + gy * gy);
    return (r - 1.0f) * r / (glen > 1e-5f ? glen : 1.0f);
}

/* Hexagonal honeycomb mesh wire intensity (0..1) at pixel (px, py). */
static float hex_mesh_intensity(float px, float py)
{
    const float r = 4.5f;
    const float s3 = 1.7320508f;
    const float hx = px / r;
    const float hy = py / r;
    /* Axial hex grid distance to nearest cell border */
    const float qx = hx / s3;
    const float qy = hy / 1.5f;
    const float row = floorf(qy + 0.5f);
    const float shift = (((int)row) & 1) ? 0.5f : 0.0f;
    const float col = floorf(qx - shift + 0.5f);

    float min_d = 99.0f;
    float second_d = 99.0f;
    for (int dr = -1; dr <= 1; ++dr) {
        const float rr = row + (float)dr;
        const float sh = (((int)rr) & 1) ? 0.5f : 0.0f;
        for (int dc = -1; dc <= 1; ++dc) {
            const float cc = col + (float)dc;
            const float cx = (cc + sh) * s3;
            const float cy = rr * 1.5f;
            const float ddx = hx - cx;
            const float ddy = hy - cy;
            const float d = sqrtf(ddx * ddx + ddy * ddy);
            if (d < min_d) {
                second_d = min_d;
                min_d = d;
            } else if (d < second_d) {
                second_d = d;
            }
        }
    }
    const float edge_dist = (second_d - min_d) * r * 0.5f;
    return 1.0f - smoothstepf(0.28f, 0.78f, edge_dist);
}

static float rounded_rect_sdf(float px, float py, float x, float y, float w, float h, float rad)
{
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float qx = fabsf(px - cx) - (w * 0.5f - rad);
    const float qy = fabsf(py - cy) - (h * 0.5f - rad);
    const float ox = qx > 0.0f ? qx : 0.0f;
    const float oy = qy > 0.0f ? qy : 0.0f;
    const float inner = (qx > qy ? qx : qy);
    return sqrtf(ox * ox + oy * oy) + (inner < 0.0f ? inner : 0.0f) - rad;
}

/* ---------- Geometry & Layout Setup ---------- */

static void compute_layout_geometry(struct nixie_renderer *r)
{
    nx_geom_t *g = &r->geom;
    if (r->style.layout == NIXIE_LAYOUT_CONSOLE) {
        /* Symmetrically balanced horizontal console with crisp mirror reflection:
         * Upright tubes (y=140..314) + reflection (y=317..412) keep optical center poised at y~240. */
        g->tw = 98;
        g->base_h = 24;
        const int glass_h = 156;
        g->th = (int)lroundf((float)glass_h + (float)g->base_h * 0.76f); /* 174 */
        const int pair_gap = 6;
        const int center_gap = 26;
        const int total_w = g->tw * 4 + pair_gap * 2 + center_gap; /* 430 */
        const int sx = ((int)NX_W - total_w) / 2; /* 25 */
        const int ty = 140;
        g->deck_y = ty + g->th + 2; /* 316 */
        g->tube_x[0] = sx;
        g->tube_x[1] = sx + g->tw + pair_gap;
        g->tube_x[2] = sx + g->tw * 2 + pair_gap + center_gap;
        g->tube_x[3] = sx + g->tw * 3 + pair_gap * 2 + center_gap;
        for (int i = 0; i < 4; ++i) g->tube_y[i] = ty;
        g->colon_cy = ty + (int)(glass_h * 0.52f);
        g->colon_bottom_y = ty + (int)(glass_h * 0.77f);
        g->mid_y = g->colon_cy;
    } else {
        /* 2x2 Precision Matrix (refined slender 148x200 tube proportions) */
        g->tw = 148;
        g->th = 200;
        g->base_h = 31;
        const int gap_x = 40;
        const int gap_y = 28;
        const int sx = ((int)NX_W - (g->tw * 2 + gap_x)) / 2; /* 72 */
        const int sy = ((int)NX_H - (g->th * 2 + gap_y)) / 2; /* 26 */
        g->tube_x[0] = sx;
        g->tube_y[0] = sy;
        g->tube_x[1] = sx + g->tw + gap_x;
        g->tube_y[1] = sy;
        g->tube_x[2] = sx;
        g->tube_y[2] = sy + g->th + gap_y;
        g->tube_x[3] = sx + g->tw + gap_x;
        g->tube_y[3] = sy + g->th + gap_y;
        g->deck_y = 0;
        g->mid_y = sy + g->th + gap_y / 2;
        g->colon_cy = g->mid_y;
        g->colon_bottom_y = g->mid_y;
    }
    g->sprite_w = g->tw + NX_SPRITE_PAD * 2;
    g->sprite_h = g->th + NX_SPRITE_PAD * 2;
}

/* ---------- Theme Backdrop Baker (480x480 Pure AMOLED Base) ---------- */

static void draw_mini_star_bg(uint16_t *buf, float sx, float sy, float sr,
                              float cr, float cg, float cb, float alpha)
{
    const int x0 = (int)floorf(sx - sr - 2.0f);
    const int x1 = (int)ceilf(sx + sr + 2.0f);
    const int y0 = (int)floorf(sy - sr - 2.0f);
    const int y1 = (int)ceilf(sy + sr + 2.0f);
    for (int y = y0; y <= y1; ++y) {
        if (y < 0 || y >= (int)NX_H) continue;
        for (int x = x0; x <= x1; ++x) {
            if (x < 0 || x >= (int)NX_W) continue;
            const float dx = fabsf((float)x + 0.5f - sx) / sr;
            const float dy = fabsf((float)y + 0.5f - sy) / sr;
            const float star = sqrtf(dx) + sqrtf(dy);
            if (star < 1.12f) {
                const float cov = 1.0f - smoothstepf(0.82f, 1.12f, star);
                buf[y * NX_W + x] = blend_rgb565_alpha(buf[y * NX_W + x], cr, cg, cb, cov * alpha);
            }
        }
    }
}

static void bake_backdrop(struct nixie_renderer *r)
{
    uint16_t *bg = r->backdrop;
    memset(bg, 0, NX_PIXELS * sizeof(uint16_t));

    const nx_palette_t *pal = &NX_PALETTES[r->style.theme];
    const nx_geom_t *g = &r->geom;

    if (r->style.theme == NIXIE_THEME_R1999) {
        /* Symmetrical antique-gold astrolabe circles, degree ticks & 46px Art-Deco frame */
        const float cx = 240.0f;
        const float cy = 240.0f;
        for (int y = 0; y < (int)NX_H; ++y) {
            const float fy = (float)y + 0.5f;
            for (int x = 0; x < (int)NX_W; ++x) {
                const float fx = (float)x + 0.5f;
                float a = 0.0f;

                /* Concentric astrolabe rings */
                const float dx = fx - cx;
                const float dy = fy - cy;
                const float dist = sqrtf(dx * dx + dy * dy);
                const float dr1 = fabsf(dist - 178.0f);
                if (dr1 < 1.25f) {
                    a += (1.0f - dr1 / 1.25f) * 0.13f;
                }
                const float dr2 = fabsf(dist - 192.0f);
                if (dr2 < 1.1f) {
                    const float ang = atan2f(dy, dx);
                    const float dash = fmodf(ang * 18.0f + 100.0f, 1.0f);
                    if (dash < 0.35f) {
                        a += (1.0f - dr2 / 1.1f) * 0.09f;
                    }
                }
                /* Astrolabe 15-degree ticks */
                if (dist >= 177.5f && dist <= 185.5f) {
                    const float deg = fmodf(atan2f(dy, dx) * (180.0f / (float)M_PI) + 360.0f, 360.0f);
                    const float near_tick = fabsf(fmodf(deg + 7.5f, 15.0f) - 7.5f);
                    const bool major = fabsf(fmodf(deg + 22.5f, 45.0f) - 22.5f) < 1.2f;
                    const float max_d = major ? 185.0f : 181.5f;
                    if (near_tick < 0.38f && dist <= max_d) {
                        a += 0.15f;
                    }
                }
                /* Subtle 46px-radius Art-Deco outer border concentric with 58px bezel */
                const float bd = fabsf(rounded_rect_sdf(fx, fy, 16.0f, 16.0f, 448.0f, 448.0f, 46.0f));
                if (bd < 1.25f) {
                    a += (1.0f - bd / 1.25f) * 0.17f;
                }
                if (a > 0.005f) {
                    bg[y * NX_W + x] = blend_rgb565_alpha(bg[y * NX_W + x], 218.0f, 178.0f, 108.0f, clampf(a, 0.0f, 0.45f));
                }
            }
        }
        draw_mini_star_bg(bg, 240.0f, 16.0f, 4.5f, 228.0f, 188.0f, 116.0f, 0.38f);
        draw_mini_star_bg(bg, 240.0f, 464.0f, 4.5f, 228.0f, 188.0f, 116.0f, 0.38f);
        draw_mini_star_bg(bg, 16.0f, 240.0f, 3.8f, 228.0f, 188.0f, 116.0f, 0.36f);
        draw_mini_star_bg(bg, 464.0f, 240.0f, 3.8f, 228.0f, 188.0f, 116.0f, 0.36f);
    } else if (r->style.theme == NIXIE_THEME_STEINS) {
        /* Subtle laboratory calibration ticks along top & bottom rails */
        const int y_top = (r->style.layout == NIXIE_LAYOUT_CONSOLE) ? 88 : 14;
        const int y_bot = (r->style.layout == NIXIE_LAYOUT_CONSOLE) ? 426 : 466;
        for (int tx = 96; tx <= 384; tx += 12) {
            const int len = ((tx - 96) % 48 == 0) ? 6 : 3;
            for (int k = 0; k < len; ++k) {
                bg[(y_top + k) * NX_W + tx] = blend_rgb565_alpha(bg[(y_top + k) * NX_W + tx], 185.0f, 130.0f, 82.0f, 0.22f);
                bg[(y_bot - k) * NX_W + tx] = blend_rgb565_alpha(bg[(y_bot - k) * NX_W + tx], 185.0f, 130.0f, 82.0f, 0.22f);
            }
        }
    }

    if (r->style.layout == NIXIE_LAYOUT_MATRIX) {
        /* Subtle horizontal warm hairline divider between HH & MM rows */
        for (int x = 74; x <= 406; ++x) {
            const float t = 1.0f - fabsf((float)x - 240.0f) / 166.0f;
            const float a = pal->line_a * smoothstepf(0.0f, 0.35f, t);
            bg[g->mid_y * NX_W + x] = blend_rgb565_alpha(bg[g->mid_y * NX_W + x], pal->line_r, pal->line_g, pal->line_b, a);
        }
    } else {
        /* Keep OLED background 100% pure 0x0000 black; draw only the delicate luminous horizon line. */
        const float er = (r->style.theme == NIXIE_THEME_R1999) ? 245.0f : 255.0f;
        const float eg = (r->style.theme == NIXIE_THEME_R1999) ? 210.0f : 176.0f;
        const float eb = (r->style.theme == NIXIE_THEME_R1999) ? 140.0f : 102.0f;
        for (int x = 24; x <= 456; ++x) {
            const float t = 1.0f - fabsf((float)x - 240.0f) / 216.0f;
            const float a = (0.14f + 0.24f * t) * smoothstepf(0.0f, 0.22f, t);
            bg[g->deck_y * NX_W + x] = blend_rgb565_alpha(bg[g->deck_y * NX_W + x], er, eg, eb, a);
        }
    }

    r->backdrop_valid = true;
}

/* ---------- Photorealistic Single-Digit Tube Sprite Baker (HDR -> RGB565) ---------- */

static void bake_digit_sprite(struct nixie_renderer *r, uint8_t digit)
{
    const nx_geom_t *g = &r->geom;
    const nx_palette_t *pal = &NX_PALETTES[r->style.theme];
    const nx_font_meta_t *fmeta = &NX_FONT_META[r->style.font];

    const int sw = g->sprite_w;
    const int sh = g->sprite_h;
    const size_t npix = (size_t)(sw * sh);
    const float tx = (float)NX_SPRITE_PAD;
    const float ty = (float)NX_SPRITE_PAD;
    const float tw = (float)g->tw;
    const float th = (float)g->th;
    const float base_h = (float)g->base_h;
    const float glass_h = th - base_h * 0.76f;
    const float glass_bot = ty + glass_h;
    const float cx = tx + tw * 0.5f;
    const float wire_scale = tw / 150.0f;
    const float glass_wall = (2.3f > 3.6f * wire_scale) ? 2.3f : (3.6f * wire_scale);

    /* Internal anode cage bounds (visible borosilicate glass air-gap). */
    const float cage_inset = tw * 0.115f;
    const float cage_l = tx + cage_inset;
    const float cage_r = tx + tw - cage_inset;
    const float cage_w = cage_r - cage_l;
    const float cage_top = ty + glass_h * 0.155f;
    const float wafer_y = glass_bot - glass_h * 0.115f;
    const float cage_h = wafer_y - cage_top;

    /* Locked proportional digit box inside cage (never stretches!). */
    float box_h = cage_h * 0.80f;
    float box_w = box_h * fmeta->aspect;
    if (box_w > cage_w * 0.76f) {
        box_w = cage_w * 0.76f;
        box_h = box_w / fmeta->aspect;
    }
    const float half_w = box_w * 0.5f;
    const float half_h = box_h * 0.5f;
    const float digit_cx = cx;
    const float digit_cy = cage_top + cage_h * 0.49f;
    const float fil_scale = (box_h / 105.0f) * fmeta->stroke_mul;

    float *hr = r->hdr_r;
    float *hg = r->hdr_g;
    float *hb = r->hdr_b;
    memset(hr, 0, npix * sizeof(float));
    memset(hg, 0, npix * sizeof(float));
    memset(hb, 0, npix * sizeof(float));

    /* Step A: Build multi-radius Gaussian neon plasma maps for the LIT digit! */
    memset(r->mask_a, 0, npix * sizeof(float));
    build_digit_segments(r, r->style.font, digit, digit_cx, digit_cy, half_w, half_h, true);
    rasterize_segments_to_mask(r, r->mask_a, sw, sh, 1.35f * fil_scale, 0.9f);

    /* Medium plasma sheath (mask_b) & wide gas bloom (mask_c) */
    const int r_mid = (int)lroundf(clampf(4.5f * fil_scale, 2.0f, 7.0f));
    const int r_wide = (int)lroundf(clampf(12.0f * fil_scale, 6.0f, 16.0f));
    blur_separable(r->mask_a, r->mask_c, r->mask_b, sw, sh, r_mid);
    blur_separable(r->mask_b, r->hdr_r, r->mask_c, sw, sh, r_wide); /* reuse hdr_r as tmp */
    memset(hr, 0, npix * sizeof(float));

    /* Step B: Base Vacuum Interior, Outer Ambient Spill, Getter Flash, Anode Cage & Ceramic Base */
    const float max_spill_r = (tw > th ? tw : th) * 0.62f;
    for (int py = 0; py < sh; ++py) {
        const float fy = (float)py + 0.5f;
        for (int px = 0; px < sw; ++px) {
            const float fx = (float)px + 0.5f;
            const size_t idx = (size_t)(py * sw + px);

            /* Outer soft plasma spill around glass fading strictly to 0 before pad edge */
            const float sdx = fx - digit_cx;
            const float sdy = fy - digit_cy;
            const float sd = sqrtf(sdx * sdx + sdy * sdy);
            const float pad_fade_x = smoothstepf(0.0f, (float)NX_SPRITE_PAD, (float)(px < sw - 1 - px ? px : sw - 1 - px));
            const float pad_fade_y = smoothstepf(0.0f, (float)NX_SPRITE_PAD, (float)(py < sh - 1 - py ? py : sh - 1 - py));
            const float pad_fade = pad_fade_x * pad_fade_y;
            const float spill_t = clampf(1.0f - sd / max_spill_r, 0.0f, 1.0f);
            const float spill = spill_t * spill_t * 0.19f * pad_fade;
            float cr = pal->amb_r * spill;
            float cg = pal->amb_g * spill;
            float cb = pal->amb_b * spill;

            const float gd = soft_dome_sdf(fx, fy, tx, ty, tw, glass_h);
            if (gd < 0.75f) {
                const float inside = 1.0f - smoothstepf(-0.75f, 0.75f, gd);
                /* Dark obsidian vacuum interior */
                const float u = clampf((fx - tx) / tw, 0.0f, 1.0f);
                const float mid_tint = 1.0f - fabsf(u - 0.5f) * 2.0f;
                float vr = 7.0f + 16.0f * mid_tint;
                float vg = 5.0f + 10.0f * mid_tint;
                float vb = 5.0f + 6.0f * mid_tint;

                /* Chamber plasma back-fill glow */
                const float c_glow = clampf(1.0f - sd / (glass_h * 0.54f), 0.0f, 1.0f);
                const float cg2 = c_glow * c_glow * 0.36f;
                vr += pal->amb_r * cg2;
                vg += pal->amb_g * cg2;
                vb += pal->amb_b * cg2;

                /* Subtle top interior chrome "Getter Flash" */
                const float getter_h = glass_h * 0.17f;
                if (fy < ty + getter_h) {
                    const float gt = 1.0f - (fy - ty) / getter_h;
                    const float ga = gt * gt * 0.28f;
                    vr = vr * (1.0f - ga) + 132.0f * ga;
                    vg = vg * (1.0f - ga) + 134.0f * ga;
                    vb = vb * (1.0f - ga) + 144.0f * ga;
                }

                /* Ceramic bottom insulator wafer & downward orange bounce glow */
                if (fy >= wafer_y && fx >= cage_l - 3.0f && fx <= cage_r + 3.0f) {
                    const float wt = clampf((fy - wafer_y) / (glass_bot - wafer_y + 1.0f), 0.0f, 1.0f);
                    vr = 42.0f * (1.0f - wt) + 12.0f * wt;
                    vg = 28.0f * (1.0f - wt) +  8.0f * wt;
                    vb = 22.0f * (1.0f - wt) +  6.0f * wt;
                    const float wg = clampf(1.0f - fabsf(fx - cx) / (tw * 0.45f), 0.0f, 1.0f) * (1.0f - wt * 0.65f);
                    vr += pal->bounce_r * wg * 0.46f;
                    vg += pal->bounce_g * wg * 0.46f;
                    vb += pal->bounce_b * wg * 0.46f;
                }

                /* Top translucent mica spacer wafer + warm under-glow */
                if (fx >= cage_l - 2.0f && fx <= cage_r + 2.0f &&
                    fy >= cage_top - 2.2f * wire_scale && fy <= cage_top + 2.0f * wire_scale) {
                    vr = vr * 0.58f + 78.0f * 0.42f;
                    vg = vg * 0.58f + 66.0f * 0.42f;
                    vb = vb * 0.58f + 58.0f * 0.42f;
                    if (fy > cage_top) {
                        const float tg = clampf(1.0f - fabsf(fx - cx) / (cage_w * 0.55f), 0.0f, 1.0f);
                        vr += pal->bounce_r * tg * 0.34f;
                        vg += pal->bounce_g * tg * 0.34f;
                        vb += pal->bounce_b * tg * 0.34f;
                    }
                }

                /* Vertical stainless steel anode support rods */
                if (fy >= cage_top && fy <= wafer_y + 4.0f) {
                    const float rl = fabsf(fx - cage_l);
                    const float rr = fabsf(fx - cage_r);
                    const float rd = rl < rr ? rl : rr;
                    if (rd < 1.2f * wire_scale + 0.5f) {
                        const float ra = 0.62f * (1.0f - smoothstepf(0.4f, 1.2f * wire_scale + 0.5f, rd));
                        vr = vr * (1.0f - ra) + 86.0f * ra;
                        vg = vg * (1.0f - ra) + 70.0f * ra;
                        vb = vb * (1.0f - ra) + 62.0f * ra;
                    }
                }

                /* Bottom 11 vertical cathode lead pins */
                if (fy >= wafer_y - 4.0f * wire_scale && fy <= glass_bot &&
                    fx >= cage_l + 4.0f && fx <= cage_r - 4.0f) {
                    const float span = cage_w - 12.0f * wire_scale;
                    const float ppos = (fx - (cage_l + 6.0f * wire_scale)) / (span > 1.0f ? span : 1.0f) * 10.0f;
                    const float pd = fabsf(ppos - floorf(ppos + 0.5f)) * (span * 0.1f);
                    if (pd < 0.9f) {
                        const float pa = 0.38f * (1.0f - pd / 0.9f);
                        const float pr = (r->style.theme == NIXIE_THEME_STEINS) ? 182.0f : 142.0f;
                        const float pg = (r->style.theme == NIXIE_THEME_STEINS) ? 128.0f : 98.0f;
                        const float pb = (r->style.theme == NIXIE_THEME_STEINS) ?  76.0f : 68.0f;
                        vr = vr * (1.0f - pa) + pr * pa;
                        vg = vg * (1.0f - pa) + pg * pa;
                        vb = vb * (1.0f - pa) + pb * pa;
                    }
                }

                /* Optional authentic trace mercury-vapor blue-violet cathode aura near base */
                if (r->style.mercury_glow) {
                    const float mdx = fx - digit_cx;
                    const float mdy = fy - (wafer_y - 6.0f * wire_scale);
                    const float md = sqrtf(mdx * mdx + mdy * mdy);
                    const float mt = clampf(1.0f - md / (tw * 0.42f), 0.0f, 1.0f);
                    const float ma = mt * mt * 0.24f;
                    vr += 100.0f * ma;
                    vg += 112.0f * ma;
                    vb += 255.0f * ma;
                }

                cr = cr * (1.0f - inside) + vr * inside;
                cg = cg * (1.0f - inside) + vg * inside;
                cb = cb * (1.0f - inside) + vb * inside;
            }

            hr[idx] = cr;
            hg[idx] = cg;
            hb[idx] = cb;
        }
    }

    /* Step C: 10-Layer Depth-Sorted Cathode Stack (Unlit Back -> Lit Plasma -> Unlit Front) */
    int lit_depth = 5;
    for (int i = 0; i < 10; ++i) {
        if (NX_STACK_ORDER[i] == digit) { lit_depth = i; break; }
    }

    /* Reuse mask_a's lit core after we composite back unlit digits using a quick direct stroke. */
    for (int depth = 0; depth < 10; ++depth) {
        const uint8_t d = NX_STACK_ORDER[depth];
        if (d == digit) {
            /* Composite multi-layer HDR neon plasma glow of the lit digit! */
            for (int py = 0; py < sh; ++py) {
                const float fy = (float)py + 0.5f;
                for (int px = 0; px < sw; ++px) {
                    const float fx = (float)px + 0.5f;
                    const size_t idx = (size_t)(py * sw + px);
                    const float wide = r->mask_c[idx];
                    const float mid = r->mask_b[idx];
                    const float core = r->mask_a[idx];
                    if (wide < 0.002f && mid < 0.002f && core < 0.002f) continue;

                    /* Slightly attenuate wide halo outside glass wall */
                    const float gd = soft_dome_sdf(fx, fy, tx, ty, tw, glass_h);
                    const float glass_atten = (gd <= 0.0f) ? 1.0f : clampf(1.0f - gd / 14.0f, 0.0f, 0.45f);

                    /* Additive multi-stage plasma sheath */
                    const float w_pow = clampf(wide * 2.5f, 0.0f, 1.15f) * glass_atten;
                    const float m_pow = clampf(mid * 2.2f, 0.0f, 1.10f) * glass_atten;
                    const float i_pow = clampf(mid * 1.45f + core * 0.55f, 0.0f, 1.0f);
                    const float c_pow = clampf(core * 1.15f, 0.0f, 1.0f);

                    hr[idx] += pal->outer_r * w_pow * 0.58f + pal->mid_r * m_pow * 0.78f;
                    hg[idx] += pal->outer_g * w_pow * 0.58f + pal->mid_g * m_pow * 0.78f;
                    hb[idx] += pal->outer_b * w_pow * 0.58f + pal->mid_b * m_pow * 0.78f;

                    /* Blend hot amber inner & white-hot incandescent core */
                    hr[idx] = hr[idx] * (1.0f - i_pow * 0.65f) + pal->inner_r * (i_pow * 0.85f);
                    hg[idx] = hg[idx] * (1.0f - i_pow * 0.65f) + pal->inner_g * (i_pow * 0.85f);
                    hb[idx] = hb[idx] * (1.0f - i_pow * 0.65f) + pal->inner_b * (i_pow * 0.85f);

                    hr[idx] = hr[idx] * (1.0f - c_pow) + pal->core_r * c_pow;
                    hg[idx] = hg[idx] * (1.0f - c_pow) + pal->core_g * c_pow;
                    hb[idx] = hb[idx] * (1.0f - c_pow) + pal->core_b * c_pow;
                }
            }
            continue;
        }

        /* Draw unlit cathode wire silhouette + subtle warm catch-light */
        const bool in_front = (depth > lit_depth);
        const int dist_z = abs(depth - lit_depth);
        const float delta = (float)depth - 4.5f;
        const float ox = digit_cx + delta * 0.22f * fil_scale;
        const float oy = digit_cy + delta * 0.14f * fil_scale;

        build_digit_segments(r, r->style.font, d, ox, oy, half_w, half_h, false);
        const float wire_r = (in_front ? 0.72f : 0.88f) * fil_scale;
        const float dark_a = clampf((in_front ? 0.44f : 0.46f) - (float)dist_z * 0.025f, 0.14f, 0.48f);
        const float catch_a = (dist_z <= 3) ? (0.14f - (float)dist_z * 0.032f) : 0.0f;
        const float wr = in_front ? 12.0f : 34.0f;
        const float wg = in_front ?  8.0f : 25.0f;
        const float wb = in_front ?  6.0f : 21.0f;

        for (uint32_t s = 0; s < r->seg_count; ++s) {
            const nx_seg_t seg = r->segs[s];
            const float sdx = seg.x1 - seg.x0;
            const float sdy = seg.y1 - seg.y0;
            const float inv_l2 = (sdx * sdx + sdy * sdy) > 1e-5f ? (1.0f / (sdx * sdx + sdy * sdy)) : 0.0f;
            int x0 = (int)floorf((seg.x0 < seg.x1 ? seg.x0 : seg.x1) - wire_r - 1.2f);
            int x1 = (int)ceilf((seg.x0 > seg.x1 ? seg.x0 : seg.x1) + wire_r + 1.2f);
            int y0 = (int)floorf((seg.y0 < seg.y1 ? seg.y0 : seg.y1) - wire_r - 1.2f);
            int y1 = (int)ceilf((seg.y0 > seg.y1 ? seg.y0 : seg.y1) + wire_r + 1.2f);
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 >= sw) x1 = sw - 1;
            if (y1 >= sh) y1 = sh - 1;

            for (int py = y0; py <= y1; ++py) {
                const float fy = (float)py + 0.5f;
                for (int px = x0; px <= x1; ++px) {
                    const float fx = (float)px + 0.5f;
                    float t = clampf(((fx - seg.x0) * sdx + (fy - seg.y0) * sdy) * inv_l2, 0.0f, 1.0f);
                    const float qx = seg.x0 + sdx * t - fx;
                    const float qy = seg.y0 + sdy * t - fy;
                    const float dd = sqrtf(qx * qx + qy * qy);
                    if (dd < wire_r + 0.85f) {
                        const float cov = 1.0f - smoothstepf(wire_r - 0.25f, wire_r + 0.85f, dd);
                        const size_t idx = (size_t)(py * sw + px);
                        const float a = cov * dark_a;
                        hr[idx] = hr[idx] * (1.0f - a) + wr * a + pal->bounce_r * cov * catch_a;
                        hg[idx] = hg[idx] * (1.0f - a) + wg * a + pal->bounce_g * cov * catch_a;
                        hb[idx] = hb[idx] * (1.0f - a) + wb * a + pal->bounce_b * cov * catch_a;
                    }
                }
            }
        }
    }

    /* Step D: Hexagonal Anode Mesh, Thick Glass Reflections & Theme-Crafted Metal Collar */
    const float collar_x = tx - tw * 0.04f;
    const float collar_w = tw * 1.08f;
    const float collar_y = glass_bot - 4.0f * wire_scale;
    const float collar_h = base_h;
    const float collar_r = 5.0f * wire_scale;
    const float sheen_y = ty + glass_h * 0.048f;

    uint16_t *out = r->sprites[digit];
    for (int py = 0; py < sh; ++py) {
        const float fy = (float)py + 0.5f;
        for (int px = 0; px < sw; ++px) {
            const float fx = (float)px + 0.5f;
            const size_t idx = (size_t)(py * sw + px);
            float cr = hr[idx];
            float cg = hg[idx];
            float cb = hb[idx];

            const float gd = soft_dome_sdf(fx, fy, tx, ty, tw, glass_h);
            if (gd < 0.9f) {
                const float inside = 1.0f - smoothstepf(-0.5f, 0.9f, gd);

                /* Front Hexagonal Anode Mesh inside cage */
                if (fx >= cage_l && fx <= cage_r && fy >= cage_top + 1.0f && fy <= wafer_y + 1.0f) {
                    const float m = hex_mesh_intensity(fx - cage_l, fy - cage_top);
                    if (m > 0.01f) {
                        const float ma = m * 0.44f;
                        cr = cr * (1.0f - ma) + 10.0f * ma;
                        cg = cg * (1.0f - ma) +  8.0f * ma;
                        cb = cb * (1.0f - ma) +  7.0f * ma;
                        /* Subtle warm glint on mesh directly over filament */
                        const float md = sqrtf((fx - digit_cx) * (fx - digit_cx) + (fy - digit_cy) * (fy - digit_cy));
                        const float mg = clampf(1.0f - md / (tw * 0.44f), 0.0f, 1.0f) * m * 0.11f;
                        cr += pal->bounce_r * mg;
                        cg += pal->bounce_g * mg;
                        cb += pal->bounce_b * mg;
                    }
                }

                /* Thick borosilicate inner-wall refraction hairline */
                const float inner_wall = fabsf(gd + glass_wall);
                if (inner_wall < 1.0f) {
                    const float wa = (1.0f - inner_wall) * 0.14f * inside;
                    cr += 255.0f * wa;
                    cg += 245.0f * wa;
                    cb += 232.0f * wa;
                }

                /* Left studio softbox reflection + sharp vertical specular glint */
                const float u = (fx - tx) / tw;
                if (u >= 0.0f && u <= 0.26f && fy >= ty + glass_h * 0.06f) {
                    const float band = expf(-powf((u - 0.075f) / 0.055f, 2.0f)) * 0.23f * inside;
                    cr += 255.0f * band;
                    cg += 250.0f * band;
                    cb += 244.0f * band;
                    const float glint_x = tx + glass_wall * 1.45f;
                    const float gdist = fabsf(fx - glint_x);
                    if (gdist < 1.4f * wire_scale && fy >= ty + glass_h * 0.14f && fy <= glass_bot - 8.0f) {
                        const float ga = (1.0f - gdist / (1.4f * wire_scale)) * 0.30f * inside;
                        cr += 255.0f * ga;
                        cg += 252.0f * ga;
                        cb += 248.0f * ga;
                    }
                }

                /* Right secondary subtle cool rim reflection */
                if (u >= 0.76f && u <= 1.0f && fy >= ty + glass_h * 0.06f) {
                    const float rband = expf(-powf((u - 0.93f) / 0.055f, 2.0f)) * 0.17f * inside;
                    cr += 225.0f * rband;
                    cg += 232.0f * rband;
                    cb += 250.0f * rband;
                }

                /* Top curved crown specular sheen */
                if (u >= 0.17f && u <= 0.83f) {
                    const float cu = (u - 0.5f) / 0.33f;
                    const float curve_y = sheen_y + cu * cu * 4.5f * wire_scale;
                    const float dy_s = fabsf(fy - curve_y);
                    if (dy_s < 1.8f * wire_scale) {
                        const float fade_x = 1.0f - cu * cu;
                        const float sa = (1.0f - dy_s / (1.8f * wire_scale)) * fade_x * 0.30f * inside;
                        cr += 255.0f * sa;
                        cg += 252.0f * sa;
                        cb += 246.0f * sa;
                    }
                }

                /* Crisp outer Fresnel glass rim contour */
                const float rim_d = fabsf(gd);
                if (rim_d < 1.15f) {
                    const float ra = (1.0f - rim_d / 1.15f) * (0.28f - 0.08f * u);
                    cr += 255.0f * ra;
                    cg += 236.0f * ra;
                    cb += 220.0f * ra;
                }
            }

            /* Pure Black AMOLED Anodized Metal Socket Collar */
            const float cd = rounded_rect_sdf(fx, fy, collar_x, collar_y, collar_w, collar_h, collar_r);
            if (cd < 0.85f) {
                const float ca = 1.0f - smoothstepf(-0.6f, 0.85f, cd);
                const float cu = clampf((fx - collar_x) / collar_w, 0.0f, 1.0f);
                const float cv = clampf((fy - collar_y) / collar_h, 0.0f, 1.0f);

                /* Cylindrical machined gunmetal shading */
                const float sheen = 0.25f * expf(-powf((cu - 0.22f) / 0.11f, 2.0f))
                                  + 0.32f * expf(-powf((cu - 0.76f) / 0.13f, 2.0f));
                float mr = 10.0f + 78.0f * sheen;
                float mg = 10.0f + 77.0f * sheen;
                float mb = 12.0f + 86.0f * sheen;

                if (r->style.theme == NIXIE_THEME_R1999) {
                    /* Delicate antique-gold double hairline bands + center diamond */
                    const float g1 = fabsf(cv - 0.42f) * collar_h;
                    const float g2 = fabsf(cv - 0.68f) * collar_h;
                    const float center_w = 1.0f - fabsf(cu - 0.5f) * 1.6f;
                    if ((g1 < 0.9f || g2 < 0.9f) && center_w > 0.0f) {
                        const float ga = 0.45f * center_w;
                        mr = mr * (1.0f - ga) + 236.0f * ga;
                        mg = mg * (1.0f - ga) + 196.0f * ga;
                        mb = mb * (1.0f - ga) + 124.0f * ga;
                    }
                    const float dm = fabsf(fx - cx) + fabsf(fy - (collar_y + collar_h * 0.55f));
                    if (dm < 3.4f * wire_scale) {
                        mr = 238.0f; mg = 198.0f; mb = 126.0f;
                    }
                } else if (r->style.theme == NIXIE_THEME_STEINS) {
                    /* Vintage bakelite + subtle vertical knurled brass locking ring */
                    if (cv >= 0.34f && cv <= 0.78f && fx >= collar_x + 6.0f && fx <= collar_x + collar_w - 6.0f) {
                        const float step = (3.6f > 4.6f * wire_scale) ? 3.6f : (4.6f * wire_scale);
                        const float k = fabsf(fmodf(fx - collar_x, step) - step * 0.5f);
                        if (k < 0.75f) {
                            mr = mr * 0.75f + 198.0f * 0.25f;
                            mg = mg * 0.75f + 148.0f * 0.25f;
                            mb = mb * 0.75f +  86.0f * 0.25f;
                        }
                    }
                } else {
                    /* Minimalist machined horizontal groove */
                    if (fabsf(cv - 0.48f) * collar_h < 0.85f) {
                        mr *= 0.35f; mg *= 0.35f; mb *= 0.35f;
                    }
                }

                /* Dynamic warm orange specular bounce on top beveled lip of collar! */
                if (fy - collar_y >= -0.4f && fy - collar_y <= 2.1f * wire_scale) {
                    const float lip_w = 1.0f - powf((cu - 0.5f) * 2.0f, 2.0f);
                    const float la = clampf(lip_w, 0.0f, 1.0f) * (1.0f - fabsf(fy - collar_y - 0.7f) / (1.5f * wire_scale));
                    if (la > 0.0f) {
                        mr += 255.0f * la * 0.85f;
                        mg += 188.0f * la * 0.85f;
                        mb += 116.0f * la * 0.85f;
                    }
                }

                /* Subtle outer collar contour */
                if (fabsf(cd) < 0.9f) {
                    const float oa = (r->style.theme == NIXIE_THEME_R1999) ? 0.16f : 0.09f;
                    mr += 220.0f * oa;
                    mg += 195.0f * oa;
                    mb += 155.0f * oa;
                }

                cr = cr * (1.0f - ca) + mr * ca;
                cg = cg * (1.0f - ca) + mg * ca;
                cb = cb * (1.0f - ca) + mb * ca;
            }

            out[idx] = pack_dithered(cr, cg, cb, (unsigned)px, (unsigned)py);
        }
    }

    r->sprite_valid[digit] = true;
}

/* ---------- Live Breathing Separator Renderers (Direct to 480x480 Frame) ---------- */

static void draw_1999_star_sep(uint16_t *fb, float cx, float cy, float rad, float pulse, float alpha_mul)
{
    const float p = (0.30f + 0.70f * pulse) * alpha_mul;
    const float max_r = rad * 3.8f;
    const int x0 = (int)floorf(cx - max_r);
    const int x1 = (int)ceilf(cx + max_r);
    const int y0 = (int)floorf(cy - max_r);
    const int y1 = (int)ceilf(cy + max_r);

    for (int y = y0; y <= y1; ++y) {
        if (y < 0 || y >= (int)NX_H) continue;
        for (int x = x0; x <= x1; ++x) {
            if (x < 0 || x >= (int)NX_W) continue;
            const float dx = (float)x + 0.5f - cx;
            const float dy = (float)y + 0.5f - cy;
            const float dist = sqrtf(dx * dx + dy * dy);
            uint16_t px = fb[y * NX_W + x];

            /* Soft champagne-amber outer aura */
            if (dist < max_r) {
                const float t = 1.0f - dist / max_r;
                const float a = t * t * 0.52f * p;
                px = blend_rgb565_alpha(px, 255.0f, 118.0f, 26.0f, a);
            }

            /* Fine antique gold diamond bezel */
            const float dm = fabsf(dx) / (rad * 1.15f) + fabsf(dy) / (rad * 1.55f);
            const float d_edge = fabsf(dm - 1.0f) * rad;
            if (d_edge < 1.0f) {
                const float da = (1.0f - d_edge) * (0.42f + 0.28f * p) * alpha_mul;
                px = blend_rgb565_alpha(px, 232.0f, 192.0f, 120.0f, da);
            }

            /* Glowing 4-point starburst filament */
            const float sx = fabsf(dx) / (rad * 0.88f);
            const float sy = fabsf(dy) / (rad * 1.18f);
            const float star = sqrtf(sx) + sqrtf(sy);
            if (star < 1.12f) {
                const float cov = (1.0f - smoothstepf(0.75f, 1.12f, star)) * p;
                px = blend_rgb565_alpha(px, 255.0f, 236.0f, 186.0f, cov);
            }
            fb[y * NX_W + x] = px;
        }
    }
}

static void draw_neon_bulb_sep(uint16_t *fb, float cx, float cy, float rad,
                               float pulse, bool is_steins, float alpha_mul)
{
    const float p = (is_steins ? (0.55f + 0.45f * pulse) : (0.25f + 0.75f * pulse)) * alpha_mul;
    const float max_r = rad * (is_steins ? 4.0f : 3.2f);
    const int x0 = (int)floorf(cx - max_r);
    const int x1 = (int)ceilf(cx + max_r);
    const int y0 = (int)floorf(cy - max_r);
    const int y1 = (int)ceilf(cy + max_r);

    for (int y = y0; y <= y1; ++y) {
        if (y < 0 || y >= (int)NX_H) continue;
        for (int x = x0; x <= x1; ++x) {
            if (x < 0 || x >= (int)NX_W) continue;
            const float dx = (float)x + 0.5f - cx;
            const float dy = (float)y + 0.5f - cy;
            const float dist = sqrtf(dx * dx + dy * dy);
            uint16_t px = fb[y * NX_W + x];

            if (dist < max_r) {
                const float t = 1.0f - dist / max_r;
                const float a = t * t * (is_steins ? 0.62f : 0.50f) * p;
                px = blend_rgb565_alpha(px, 255.0f, is_steins ? 68.0f : 80.0f, 12.0f, a);
            }

            /* Mini glass bulb rim */
            const float rim_r = rad + (is_steins ? 2.8f : 2.0f);
            if (fabsf(dist - rim_r) < 0.95f) {
                px = blend_rgb565_alpha(px, 240.0f, 210.0f, 185.0f, (1.0f - fabsf(dist - rim_r) / 0.95f) * 0.22f * alpha_mul);
            }

            /* Incandescent neon plasma core */
            if (dist < rad * 1.15f) {
                const float ct = clampf(1.0f - dist / (rad * 1.15f), 0.0f, 1.0f);
                const float cr = 255.0f;
                const float cg = 60.0f + 188.0f * ct * ct;
                const float cb = 10.0f + 210.0f * ct * ct * ct;
                px = blend_rgb565_alpha(px, cr, cg, cb, clampf(ct * 1.4f, 0.0f, 1.0f) * p);
            }
            fb[y * NX_W + x] = px;
        }
    }
}

static void draw_theme_separator(const struct nixie_renderer *r, float pulse,
                                 bool reflected, float alpha_mul)
{
    const nx_geom_t *g = &r->geom;
    const float cx = 240.0f;
    float cy = (float)g->colon_cy;
    float by = (float)g->colon_bottom_y;
    if (reflected) {
        cy = (float)g->deck_y + 0.68f * ((float)g->deck_y - cy);
        by = (float)g->deck_y + 0.68f * ((float)g->deck_y - by);
    }

    if (r->style.theme == NIXIE_THEME_R1999) {
        if (r->style.layout == NIXIE_LAYOUT_CONSOLE) {
            if (!reflected) {
                for (int dy = -38; dy <= 38; ++dy) {
                    const int py = (int)cy + dy;
                    if (py < 0 || py >= (int)NX_H) continue;
                    const float a = (1.0f - fabsf((float)dy) / 38.0f) * 0.28f;
                    r->frame[py * NX_W + 240] = blend_rgb565_alpha(r->frame[py * NX_W + 240], 218.0f, 178.0f, 108.0f, a);
                }
            }
            draw_1999_star_sep(r->frame, cx, cy, 6.2f, pulse, alpha_mul);
        } else {
            draw_1999_star_sep(r->frame, cx, (float)g->mid_y, 7.0f, pulse, alpha_mul);
        }
    } else if (r->style.theme == NIXIE_THEME_STEINS) {
        if (r->style.layout == NIXIE_LAYOUT_CONSOLE) {
            draw_neon_bulb_sep(r->frame, cx, by, 4.5f, pulse, true, alpha_mul);
        } else {
            draw_neon_bulb_sep(r->frame, cx, (float)g->mid_y, 5.2f, pulse, true, alpha_mul);
        }
    } else {
        if (r->style.layout == NIXIE_LAYOUT_CONSOLE) {
            const float off = reflected ? 15.0f : 21.0f;
            draw_neon_bulb_sep(r->frame, cx, cy - off, 4.3f, pulse, false, alpha_mul);
            draw_neon_bulb_sep(r->frame, cx, cy + off, 4.3f, pulse, false, alpha_mul);
        } else {
            draw_neon_bulb_sep(r->frame, cx - 11.0f, (float)g->mid_y, 4.5f, pulse, false, alpha_mul);
            draw_neon_bulb_sep(r->frame, cx + 11.0f, (float)g->mid_y, 4.5f, pulse, false, alpha_mul);
        }
    }
}

static void draw_worldline_decimal_sep(const struct nixie_renderer *r, float pulse,
                                       bool reflected, float alpha_mul)
{
    const nx_geom_t *g = &r->geom;
    if (r->style.layout == NIXIE_LAYOUT_CONSOLE) {
        /* Between Tube 0 and Tube 1 near the lower cathode (D.DDD format: e.g. 1.048). */
        const float dx = 0.5f * ((float)(g->tube_x[0] + g->tw) + (float)g->tube_x[1]);
        float dy = (float)g->colon_bottom_y + 4.0f;
        if (reflected) {
            dy = (float)g->deck_y + 0.68f * ((float)g->deck_y - dy);
        }
        draw_neon_bulb_sep(r->frame, dx, dy, 4.8f, pulse, true, alpha_mul);
    } else if (!reflected) {
        /* 2x2 Matrix: beside Tube 0 lower-right corner (1. / 0 4 8). */
        const float dx = (float)(g->tube_x[0] + g->tw) + 18.0f;
        const float dy = (float)(g->tube_y[0] + g->th) - 46.0f;
        draw_neon_bulb_sep(r->frame, dx, dy, 5.4f, pulse, true, alpha_mul);
    }
}

static void draw_pomodoro_progress_bar(const struct nixie_renderer *r, float pulse)
{
    if (!r->pomo_active) return;
    const nx_geom_t *g = &r->geom;
    const nx_palette_t *pal = &NX_PALETTES[r->style.theme];
    const float prog = clampf(r->pomo_progress, 0.0f, 1.0f);

    const int bar_y = (r->style.layout == NIXIE_LAYOUT_CONSOLE) ? g->deck_y : g->mid_y;
    const float max_half = (r->style.layout == NIXIE_LAYOUT_CONSOLE) ? 210.0f : 162.0f;
    const float half_len = max_half * prog;
    if (half_len < 1.5f) return;

    const float bright = r->pomo_paused ? (0.45f + 0.25f * pulse) : 0.92f;
    const int x0 = (int)floorf(240.0f - half_len);
    const int x1 = (int)ceilf(240.0f + half_len);

    for (int dy = -1; dy <= 1; ++dy) {
        const int py = bar_y + dy;
        if (py < 0 || py >= (int)NX_H) continue;
        const float row_a = (dy == 0) ? 0.90f : 0.34f;
        for (int x = x0; x <= x1; ++x) {
            if (x < 0 || x >= (int)NX_W) continue;
            const float edge_dist = (float)((x - x0) < (x1 - x) ? (x - x0) : (x1 - x));
            const float cap = smoothstepf(0.0f, 5.0f, edge_dist);
            const float a = row_a * bright * (0.35f + 0.65f * cap);
            r->frame[py * NX_W + x] = blend_rgb565_alpha(
                r->frame[py * NX_W + x], pal->inner_r, pal->inner_g, pal->inner_b, a);
        }
    }
}

/* ---------- Fast Real-Time Frame Compositor (<5ms in PSRAM) ---------- */

static void blit_tube_sprite(const struct nixie_renderer *r, int tube_idx, uint32_t flicker_q8)
{
    const nx_geom_t *g = &r->geom;
    const nx_tube_state_t *t = &r->tubes[tube_idx];
    const uint16_t *sp_cur = r->sprites[t->current];
    const uint16_t *sp_prev = r->sprites[t->prev];
    const bool crossfade = (t->fade < 0.99f && t->prev != t->current && r->sprite_valid[t->prev]);
    const uint32_t fade_q8 = (uint32_t)(clampf(t->fade, 0.0f, 1.0f) * 256.0f);

    const int dst_x0 = g->tube_x[tube_idx] - NX_SPRITE_PAD;
    const int dst_y0 = g->tube_y[tube_idx] - NX_SPRITE_PAD;
    const int sw = g->sprite_w;
    const int sh = g->sprite_h;

    for (int sy = 0; sy < sh; ++sy) {
        const int dy = dst_y0 + sy;
        if (dy < 0 || dy >= (int)NX_H) continue;
        uint16_t *drow = r->frame + dy * NX_W;
        const uint16_t *crow = sp_cur + sy * sw;
        const uint16_t *prow = sp_prev + sy * sw;
        for (int sx = 0; sx < sw; ++sx) {
            const int dx = dst_x0 + sx;
            if (dx < 0 || dx >= (int)NX_W) continue;
            uint16_t px = crossfade ? lerp_rgb565(prow[sx], crow[sx], fade_q8) : crow[sx];
            if (px == 0U) continue;
            /* Inside tube body: replace cleanly; in outer glow pad: additive blend! */
            const bool in_pad = (sx < NX_SPRITE_PAD || sx >= sw - NX_SPRITE_PAD ||
                                 sy < NX_SPRITE_PAD || sy >= sh - NX_SPRITE_PAD);
            if (in_pad) {
                drow[dx] = add_rgb565_scaled(drow[dx], px, flicker_q8);
            } else if (flicker_q8 >= 255U) {
                drow[dx] = px;
            } else {
                uint32_t pr, pg, pb;
                unpack_rgb565(px, &pr, &pg, &pb);
                pr = (pr * flicker_q8) >> 8;
                pg = (pg * flicker_q8) >> 8;
                pb = (pb * flicker_q8) >> 8;
                drow[dx] = (uint16_t)(((pr & 0xF8U) << 8) | ((pg & 0xFCU) << 3) | (pb >> 3));
            }
        }
    }

    /* Console Mode: Crisp Mirrored Reflection onto Pure Black OLED Deck */
    if (r->style.layout == NIXIE_LAYOUT_CONSOLE) {
        const int deck_y = g->deck_y;
        const int refl_h = 98;
        for (int ry = 1; ry < refl_h; ++ry) {
            const int dy = deck_y + ry;
            if (dy >= (int)NX_H) break;
            /* Inverse vertical reflection with 0.68x foreshortening */
            const int src_world_y = deck_y - (int)((float)ry / 0.68f);
            const int sy = src_world_y - dst_y0;
            if (sy < 0 || sy >= sh) continue;

            const float falloff = 1.0f - (float)ry / (float)refl_h;
            const uint32_t scale_q8 = (uint32_t)(falloff * falloff * 0.48f * (float)flicker_q8);
            if (scale_q8 < 3U) continue;

            uint16_t *drow = r->frame + dy * NX_W;
            const uint16_t *crow = sp_cur + sy * sw;
            const uint16_t *prow = sp_prev + sy * sw;
            for (int sx = 0; sx < sw; ++sx) {
                const int dx = dst_x0 + sx;
                if (dx < 0 || dx >= (int)NX_W) continue;
                const uint16_t px = crossfade ? lerp_rgb565(prow[sx], crow[sx], fade_q8) : crow[sx];
                if (px != 0U) {
                    drow[dx] = add_rgb565_scaled(drow[dx], px, scale_q8);
                }
            }
        }
    }
}

static void draw_canvas_cb(const esp_gsp_canvas_surface_t *surface, void *ctx)
{
    const struct nixie_renderer *r = ctx;
    for (unsigned y = 0; y < surface->height; ++y) {
        const uint16_t *src = r->frame + (surface->y + y) * NX_W + surface->x;
        uint8_t *dst = (uint8_t *)surface->pixels + y * surface->stride_bytes;
        if (surface->pixel_format == ESP_GSP_CANVAS_PIXEL_RGB565) {
            memcpy(dst, src, surface->width * sizeof(*src));
        } else {
            for (unsigned x = 0; x < surface->width; ++x) {
                uint32_t rr, gg, bb;
                unpack_rgb565(src[x], &rr, &gg, &bb);
                *dst++ = (uint8_t)rr;
                *dst++ = (uint8_t)gg;
                *dst++ = (uint8_t)bb;
            }
        }
    }
}

/* ---------- Public API ---------- */

uint32_t nixie_theme_accent_rgb888(nixie_theme_t theme)
{
    switch (theme) {
    case NIXIE_THEME_R1999:   return 0xE4B65EU; /* Antique champagne gold */
    case NIXIE_THEME_STEINS:  return 0xFF5B14U; /* Soviet IN-14 neon vermilion */
    case NIXIE_THEME_CLASSIC:
    default:                  return 0xFF7E24U; /* Classic IN-18 warm amber */
    }
}

esp_gsp_err_t nixie_renderer_create(esp_gsp_handle_t ui,
                                    uint16_t canvas_bind,
                                    const nixie_style_t *initial_style,
                                    nixie_renderer_t *out_renderer)
{
    if (!ui || !canvas_bind || !initial_style || !out_renderer) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_renderer = NULL;

    struct nixie_renderer *r = calloc(1, sizeof(*r));
    if (!r) return ESP_GSP_ERR_NO_MEM;

    r->frame = NX_CALLOC(NX_PIXELS, sizeof(uint16_t));
    r->backdrop = NX_CALLOC(NX_PIXELS, sizeof(uint16_t));
    r->hdr_r = NX_ALLOC(NX_MAX_SPRITE_PIXELS * sizeof(float));
    r->hdr_g = NX_ALLOC(NX_MAX_SPRITE_PIXELS * sizeof(float));
    r->hdr_b = NX_ALLOC(NX_MAX_SPRITE_PIXELS * sizeof(float));
    r->mask_a = NX_ALLOC(NX_MAX_SPRITE_PIXELS * sizeof(float));
    r->mask_b = NX_ALLOC(NX_MAX_SPRITE_PIXELS * sizeof(float));
    r->mask_c = NX_ALLOC(NX_MAX_SPRITE_PIXELS * sizeof(float));

    bool ok = (r->frame && r->backdrop && r->hdr_r && r->hdr_g && r->hdr_b &&
               r->mask_a && r->mask_b && r->mask_c);
    for (int d = 0; d < 10 && ok; ++d) {
        r->sprites[d] = NX_CALLOC(NX_MAX_SPRITE_PIXELS, sizeof(uint16_t));
        if (!r->sprites[d]) ok = false;
    }
    if (!ok) {
        nixie_renderer_destroy(&r);
        return ESP_GSP_ERR_NO_MEM;
    }

    r->ui = ui;
    r->canvas_bind = canvas_bind;
    r->style = *initial_style;
    compute_layout_geometry(r);
    for (int i = 0; i < 4; ++i) {
        r->tubes[i].current = 0;
        r->tubes[i].prev = 0;
        r->tubes[i].fade = 1.0f;
    }

    const esp_gsp_err_t err = esp_gsp_canvas_set_draw_cb(ui, canvas_bind, draw_canvas_cb, r);
    if (err != ESP_GSP_OK) {
        nixie_renderer_destroy(&r);
        return err;
    }

    *out_renderer = r;
    return ESP_GSP_OK;
}

void nixie_renderer_destroy(nixie_renderer_t *renderer)
{
    if (!renderer || !*renderer) return;
    struct nixie_renderer *r = *renderer;
#ifdef ESP_PLATFORM
    if (r->ui && r->canvas_bind) {
        (void)esp_gsp_canvas_stop(r->ui, r->canvas_bind);
    }
#endif
    for (int d = 0; d < 10; ++d) free(r->sprites[d]);
    free(r->mask_c);
    free(r->mask_b);
    free(r->mask_a);
    free(r->hdr_b);
    free(r->hdr_g);
    free(r->hdr_r);
    free(r->backdrop);
    free(r->frame);
    free(r);
    *renderer = NULL;
}

void nixie_renderer_set_style(nixie_renderer_t r, const nixie_style_t *style)
{
    if (!r || !style) return;
    const bool backdrop_changed = (r->style.theme != style->theme ||
                                   r->style.layout != style->layout);
    const bool sprites_changed = (backdrop_changed ||
                                  r->style.font != style->font ||
                                  r->style.mercury_glow != style->mercury_glow);
    r->style = *style;
    if (backdrop_changed) {
        compute_layout_geometry(r);
        r->backdrop_valid = false;
    }
    if (sprites_changed) {
        memset(r->sprite_valid, 0, sizeof(r->sprite_valid));
    }
}

void nixie_renderer_trigger_slot(nixie_renderer_t r)
{
    if (!r) return;
    r->worldline_active = false;
    /* Ensure all 10 digits are baked before starting smooth 30fps cascade. */
    if (!r->backdrop_valid) bake_backdrop(r);
    for (uint8_t d = 0; d < 10; ++d) {
        if (!r->sprite_valid[d]) bake_digit_sprite(r, d);
    }
    for (int i = 0; i < 4; ++i) {
        r->tubes[i].slot_active = true;
        r->tubes[i].slot_steps = (uint8_t)(10 + i * 3);
        r->tubes[i].slot_timer = (float)i * 0.04f;
    }
}

void nixie_renderer_trigger_worldline(nixie_renderer_t r,
                                      const uint8_t digits[4],
                                      uint32_t hold_ms)
{
    if (!r || !digits) return;
    if (!r->backdrop_valid) bake_backdrop(r);
    for (uint8_t d = 0; d < 10; ++d) {
        if (!r->sprite_valid[d]) bake_digit_sprite(r, d);
    }
    r->worldline_active = true;
    r->worldline_hold_sec = (float)(hold_ms > 500U ? hold_ms : 3200U) * 0.001f;
    for (int i = 0; i < 4; ++i) {
        r->worldline_digits[i] = digits[i] % 10U;
        r->tubes[i].slot_active = true;
        /* Classic anime left-to-right staggered Divergence Meter lock-in! */
        r->tubes[i].slot_steps = (uint8_t)(8 + i * 6);
        r->tubes[i].slot_timer = 0.02f;
    }
}

bool nixie_renderer_is_worldline_active(nixie_renderer_t r)
{
    return r ? r->worldline_active : false;
}

void nixie_renderer_set_pomodoro_visual(nixie_renderer_t r,
                                        bool active,
                                        bool paused,
                                        bool finished,
                                        float progress_0_to_1)
{
    if (!r) return;
    r->pomo_active = active;
    r->pomo_paused = paused;
    r->pomo_finished = finished;
    r->pomo_progress = clampf(progress_0_to_1, 0.0f, 1.0f);
}

void nixie_renderer_tick(nixie_renderer_t r,
                         uint32_t now_ms,
                         uint8_t left_val,
                         uint8_t right_val,
                         float sec_float,
                         bool render_visible,
                         bool force_redraw)
{
    if (!r) return;

    float dt = 0.033f;
    if (r->last_tick_ms != 0U && now_ms > r->last_tick_ms) {
        dt = (float)(now_ms - r->last_tick_ms) * 0.001f;
        if (dt > 0.08f) dt = 0.08f;
    }
    r->last_tick_ms = now_ms;

    uint8_t targets[4];
    if (r->worldline_active) {
        for (int i = 0; i < 4; ++i) targets[i] = r->worldline_digits[i];
    } else {
        targets[0] = (uint8_t)((left_val / 10U) % 10U);
        targets[1] = (uint8_t)(left_val % 10U);
        targets[2] = (uint8_t)((right_val / 10U) % 10U);
        targets[3] = (uint8_t)(right_val % 10U);
    }

    bool animating = false;
    bool any_spinning = false;
    for (int i = 0; i < 4; ++i) {
        nx_tube_state_t *t = &r->tubes[i];
        if (t->slot_active) {
            animating = true;
            any_spinning = true;
            t->slot_timer -= dt;
            if (t->slot_timer <= 0.0f) {
                t->prev = t->current;
                if (t->slot_steps > 1U) {
                    /* Rapid high-energy cathode cycling during worldline jump */
                    const uint8_t step = r->worldline_active ? 3U : 1U;
                    t->current = (uint8_t)((t->current + step) % 10U);
                    t->slot_steps--;
                    t->slot_timer = r->worldline_active
                        ? (0.042f + (1.0f / (float)(t->slot_steps + 2U)) * 0.045f)
                        : (0.055f + (1.0f / (float)(t->slot_steps + 2U)) * 0.035f);
                    t->fade = 0.35f;
                } else {
                    t->current = targets[i];
                    t->slot_active = false;
                    t->fade = 0.0f;
                }
            }
        } else if (t->current != targets[i]) {
            t->prev = t->current;
            t->current = targets[i];
            t->fade = 0.0f;
            animating = true;
        }
        if (t->fade < 1.0f) {
            t->fade += dt / 0.17f;
            if (t->fade > 1.0f) t->fade = 1.0f;
            animating = true;
        }
    }

    /* Count down worldline hold duration once all 4 tubes have locked in. */
    if (r->worldline_active && !any_spinning) {
        r->worldline_hold_sec -= dt;
        if (r->worldline_hold_sec <= 0.0f) {
            r->worldline_active = false;
            force_redraw = true;
        }
    }

    if (!render_visible && !force_redraw) {
        /* Incrementally pre-bake 1 idle digit per tick even while on menu page. */
        if (!r->backdrop_valid) {
            bake_backdrop(r);
        } else {
            for (uint8_t d = 0; d < 10; ++d) {
                if (!r->sprite_valid[d]) {
                    bake_digit_sprite(r, d);
                    break;
                }
            }
        }
        return;
    }

    /* Frame rate pacing: ~25fps during slot-machine/crossfade, ~15fps idle. */
    const uint32_t min_interval_ms = animating ? 36U : 62U;
    if (!force_redraw && (now_ms - r->last_frame_ms) < min_interval_ms) {
        return;
    }
    r->last_frame_ms = now_ms;

    if (!r->backdrop_valid) bake_backdrop(r);
    /* Immediately bake any currently visible digit (max 4), plus 1 idle digit lazily. */
    for (int i = 0; i < 4; ++i) {
        if (!r->sprite_valid[r->tubes[i].current]) {
            bake_digit_sprite(r, r->tubes[i].current);
        }
        if (r->tubes[i].fade < 0.99f && !r->sprite_valid[r->tubes[i].prev]) {
            bake_digit_sprite(r, r->tubes[i].prev);
        }
    }
    if (!animating) {
        for (uint8_t d = 0; d < 10; ++d) {
            if (!r->sprite_valid[d]) {
                bake_digit_sprite(r, d);
                break;
            }
        }
    }

    /* Composite full 480x480 frame in PSRAM */
    memcpy(r->frame, r->backdrop, NX_PIXELS * sizeof(uint16_t));

    const float now_s = (float)now_ms * 0.001f;
    float flicker = r->style.flicker
        ? (0.968f + 0.019f * sinf(now_s * 37.0f) + 0.013f * sinf(now_s * 113.0f))
        : 1.0f;

    /* Visual state modulation for Pomodoro pause (gentle dim) or completion (rhythmic pulse). */
    if (!r->worldline_active && r->pomo_active) {
        if (r->pomo_finished) {
            flicker *= 0.55f + 0.45f * (0.5f + 0.5f * sinf(now_s * 7.5f));
        } else if (r->pomo_paused) {
            flicker *= 0.68f + 0.10f * sinf(now_s * 2.4f);
        }
    }
    const uint32_t flk_q8 = (uint32_t)clampf(flicker * 256.0f, 120.0f, 256.0f);

    for (int i = 0; i < 4; ++i) {
        blit_tube_sprite(r, i, flk_q8);
    }

    const float pulse = 0.5f + 0.5f * sinf(sec_float * (float)(2.0 * M_PI) - (float)(M_PI * 0.5));
    if (r->worldline_active) {
        /* Divergence Meter decimal point after Digit 0 (e.g. 1.048). */
        if (r->style.layout == NIXIE_LAYOUT_CONSOLE) {
            draw_worldline_decimal_sep(r, pulse, true, 0.45f);
        }
        draw_worldline_decimal_sep(r, pulse, false, 1.0f);
    } else {
        if (r->pomo_active) {
            draw_pomodoro_progress_bar(r, pulse);
        }
        if (r->style.layout == NIXIE_LAYOUT_CONSOLE) {
            draw_theme_separator(r, pulse, true, 0.45f);
        }
        draw_theme_separator(r, pulse, false, 1.0f);
    }

    const gsp_rect_t dirty = { 0, 0, (int16_t)NX_W, (int16_t)NX_H };
    (void)esp_gsp_canvas_invalidate_dirty(r->ui, r->canvas_bind, dirty);
}
