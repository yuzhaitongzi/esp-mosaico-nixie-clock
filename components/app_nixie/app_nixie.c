// SPDX-License-Identifier: Apache-2.0

#include "app_nixie.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "app_haptics.h"
#include "app_imu_shake.h"
#include "app_wifi_time.h"
#define GSP_BUNDLE_ENABLE_RAW_IDS
#include "bundle_gsp.h"
#include "nixie_renderer.h"

#ifdef ESP_PLATFORM
#include "bsp/display.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"
#endif

#define NIXIE_TICK_MS 32U
#define NIXIE_TZ_OFFSET_SEC (8 * 3600)
#define NIXIE_MIN_VALID_EPOCH 1700000000LL
#define NIXIE_DEFAULT_START_SEC (16 * 3600 + 15 * 60)

#define PAGE_CLOCK 0U
#define PAGE_POMO  1U
#define PAGE_STYLE 2U
#define PAGE_TIME  3U
#define PAGE_WIFI  4U

typedef enum {
    POMO_IDLE = 0,
    POMO_RUNNING = 1,
    POMO_PAUSED = 2,
    POMO_DONE = 3,
} pomo_state_t;

static const int BRIGHTNESS_TABLE[3] = { 35, 75, 100 };
static const uint32_t POMO_PRESETS_SEC[3] = { 5U * 60U, 25U * 60U, 45U * 60U };

/* Iconic Steins;Gate canon Divergence Meter worldlines (4-tube D.DDD format). */
static const uint8_t STEINS_WORLDLINES[][4] = {
    { 1, 0, 4, 8 }, /* 1.048596 — Steins;Gate! */
    { 0, 5, 7, 1 }, /* 0.571024 — Alpha */
    { 1, 1, 3, 0 }, /* 1.130426 — Beta */
    { 0, 4, 0, 9 }, /* 0.409420 — Alpha */
    { 0, 3, 3, 7 }, /* 0.337187 — Alpha */
    { 0, 5, 2, 3 }, /* 0.523299 — Alpha */
    { 0, 0, 0, 0 }, /* 0.000000 — Zero */
    { 1, 0, 4, 8 }, /* Extra weight for hitting Steins;Gate */
};
#define WORLDLINE_COUNT (sizeof(STEINS_WORLDLINES) / sizeof(STEINS_WORLDLINES[0]))

struct app_nixie {
    esp_gsp_handle_t ui;
    nixie_renderer_t renderer;
    void *tick_timer;

    nixie_style_t style;
    uint8_t brightness_level;
    int32_t manual_offset_sec;
    uint8_t active_page;
    uint8_t last_hours;
    uint8_t last_minutes;
    bool time_labels_dirty;
    bool force_clock_redraw;
    uint32_t boot_ms;

    /* Pomodoro timer state */
    pomo_state_t pomo_state;
    uint8_t pomo_preset_idx; /* 0=5m, 1=25m, 2=45m */
    uint32_t pomo_total_ms;
    uint32_t pomo_remain_ms;
    uint32_t pomo_last_ms;
    uint32_t pomo_last_disp_sec;
    uint8_t pomo_alarm_pulses;
    uint32_t pomo_next_alarm_ms;

    /* Steins;Gate shake / RPC worldline trigger */
    atomic_bool external_worldline_req;
    uint32_t worldline_seq;

    /* Wi-Fi & NTP page state */
    app_wifi_snapshot_t wifi_snap;
    uint32_t wifi_last_poll_ms;
    uint8_t wifi_list_page;
    bool wifi_ui_dirty;
    bool wifi_kb_open;
    bool wifi_auto_scanned;
    char wifi_target_ssid[33];
    char wifi_pass_buf[65];

    esp_gsp_err_t last_error;
};

static uint32_t monotonic_ms(void)
{
#ifdef ESP_PLATFORM
    return (uint32_t)(esp_timer_get_time() / 1000LL);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint32_t)((uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL);
#endif
}

static uint32_t random_u32(uint32_t seq)
{
#ifdef ESP_PLATFORM
    (void)seq;
    return esp_random();
#else
    return (uint32_t)rand() ^ (seq * 2654435761U);
#endif
}

static void remember_error(struct app_nixie *s, esp_gsp_err_t err)
{
    if (err != ESP_GSP_OK) {
        s->last_error = err;
    }
}

static void apply_hardware_brightness(uint8_t level)
{
    if (level > 2U) level = 1U;
#ifdef ESP_PLATFORM
    (void)bsp_display_brightness_set(BRIGHTNESS_TABLE[level]);
#else
    (void)level;
#endif
}

static void load_settings_nvs(struct app_nixie *s)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h = 0;
    if (nvs_open("nixie_cfg", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v = 0;
    if (nvs_get_u8(h, "theme", &v) == ESP_OK && v < NIXIE_THEME_COUNT) {
        s->style.theme = (nixie_theme_t)v;
    }
    if (nvs_get_u8(h, "layout", &v) == ESP_OK && v < NIXIE_LAYOUT_COUNT) {
        s->style.layout = (nixie_layout_t)v;
    }
    if (nvs_get_u8(h, "font", &v) == ESP_OK && v < NIXIE_FONT_COUNT) {
        s->style.font = (nixie_font_t)v;
    }
    if (nvs_get_u8(h, "mercury", &v) == ESP_OK) {
        s->style.mercury_glow = (v != 0U);
    }
    if (nvs_get_u8(h, "flicker", &v) == ESP_OK) {
        s->style.flicker = (v != 0U);
    }
    if (nvs_get_u8(h, "bright", &v) == ESP_OK && v <= 2U) {
        s->brightness_level = v;
    }
    if (nvs_get_u8(h, "pomo_pre", &v) == ESP_OK && v <= 2U) {
        s->pomo_preset_idx = v;
    }
    int32_t off = 0;
    if (nvs_get_i32(h, "t_off", &off) == ESP_OK) {
        s->manual_offset_sec = off;
    }
    nvs_close(h);
#else
    (void)s;
#endif
}

static void save_settings_nvs(const struct app_nixie *s)
{
#ifdef ESP_PLATFORM
    nvs_handle_t h = 0;
    if (nvs_open("nixie_cfg", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    (void)nvs_set_u8(h, "theme", (uint8_t)s->style.theme);
    (void)nvs_set_u8(h, "layout", (uint8_t)s->style.layout);
    (void)nvs_set_u8(h, "font", (uint8_t)s->style.font);
    (void)nvs_set_u8(h, "mercury", s->style.mercury_glow ? 1U : 0U);
    (void)nvs_set_u8(h, "flicker", s->style.flicker ? 1U : 0U);
    (void)nvs_set_u8(h, "bright", s->brightness_level);
    (void)nvs_set_u8(h, "pomo_pre", s->pomo_preset_idx);
    (void)nvs_set_i32(h, "t_off", s->manual_offset_sec);
    (void)nvs_commit(h);
    nvs_close(h);
#else
    (void)s;
#endif
}

static void compute_display_time(const struct app_nixie *s,
                                 uint32_t now_ms,
                                 uint8_t *out_h,
                                 uint8_t *out_m,
                                 float *out_sec_float)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t total_sec = 0;
    float frac_sec = (float)tv.tv_usec * 1e-6f;

    if ((int64_t)tv.tv_sec >= NIXIE_MIN_VALID_EPOCH) {
        total_sec = (int64_t)tv.tv_sec + NIXIE_TZ_OFFSET_SEC + (int64_t)s->manual_offset_sec;
    } else {
        const uint32_t elapsed_ms = now_ms - s->boot_ms;
        total_sec = (int64_t)NIXIE_DEFAULT_START_SEC + (int64_t)(elapsed_ms / 1000U) +
                    (int64_t)s->manual_offset_sec;
        frac_sec = (float)(elapsed_ms % 1000U) * 0.001f;
    }

    int64_t day_sec = total_sec % 86400LL;
    if (day_sec < 0) day_sec += 86400LL;
    *out_h = (uint8_t)((day_sec / 3600LL) % 24LL);
    *out_m = (uint8_t)((day_sec / 60LL) % 60LL);
    *out_sec_float = (float)(day_sec % 60LL) + frac_sec;
}

static void sync_pomo_ui(struct app_nixie *s)
{
    esp_gsp_handle_t ui = s->ui;
    const uint32_t disp_sec = (s->pomo_remain_ms + 999U) / 1000U;
    const uint32_t mm = disp_sec / 60U;
    const uint32_t ss = disp_sec % 60U;

    char tbuf[16];
    snprintf(tbuf, sizeof(tbuf), "%02u:%02u", (unsigned)(mm % 100U), (unsigned)ss);
    remember_error(s, gsp_nixie_pomo_time_val_set_text(ui, tbuf));
    s->pomo_last_disp_sec = disp_sec;

    remember_error(s, gsp_nixie_act_pomo_5m_set_visible(ui, s->pomo_preset_idx == 0U));
    remember_error(s, gsp_nixie_act_pomo_25m_set_visible(ui, s->pomo_preset_idx == 1U));
    remember_error(s, gsp_nixie_act_pomo_45m_set_visible(ui, s->pomo_preset_idx == 2U));

    if (s->pomo_state == POMO_RUNNING) {
        remember_error(s, gsp_nixie_pomo_status_val_set_text(ui, "专注进行中 · 点击首页暂停"));
        remember_error(s, gsp_nixie_pomo_btn_label_set_text(ui, "暂停专注"));
    } else if (s->pomo_state == POMO_PAUSED) {
        remember_error(s, gsp_nixie_pomo_status_val_set_text(ui, "已暂停 · 点击继续专注"));
        remember_error(s, gsp_nixie_pomo_btn_label_set_text(ui, "继续专注"));
    } else if (s->pomo_state == POMO_DONE) {
        remember_error(s, gsp_nixie_pomo_status_val_set_text(ui, "专注完成！点击返回时钟"));
        remember_error(s, gsp_nixie_pomo_btn_label_set_text(ui, "重新开始"));
    } else {
        static const char *const IDLE_LABELS[3] = {
            "短休模式 · 5 分钟",
            "番茄专注 · 25 分钟",
            "深度专注 · 45 分钟",
        };
        remember_error(s, gsp_nixie_pomo_status_val_set_text(ui, IDLE_LABELS[s->pomo_preset_idx]));
        remember_error(s, gsp_nixie_pomo_btn_label_set_text(ui, "开始专注"));
    }
}

static void sync_menu_ui(struct app_nixie *s)
{
    esp_gsp_handle_t ui = s->ui;
    remember_error(s, gsp_nixie_theme_set_accent_rgb888(
        ui, nixie_theme_accent_rgb888(s->style.theme)));

    remember_error(s, gsp_nixie_act_theme_r1999_set_visible(ui, s->style.theme == NIXIE_THEME_R1999));
    remember_error(s, gsp_nixie_act_theme_steins_set_visible(ui, s->style.theme == NIXIE_THEME_STEINS));
    remember_error(s, gsp_nixie_act_theme_classic_set_visible(ui, s->style.theme == NIXIE_THEME_CLASSIC));

    remember_error(s, gsp_nixie_act_layout_console_set_visible(ui, s->style.layout == NIXIE_LAYOUT_CONSOLE));
    remember_error(s, gsp_nixie_act_layout_matrix_set_visible(ui, s->style.layout == NIXIE_LAYOUT_MATRIX));

    remember_error(s, gsp_nixie_act_font_r1999_set_visible(ui, s->style.font == NIXIE_FONT_R1999));
    remember_error(s, gsp_nixie_act_font_steins_set_visible(ui, s->style.font == NIXIE_FONT_STEINS));
    remember_error(s, gsp_nixie_act_font_in18_set_visible(ui, s->style.font == NIXIE_FONT_IN18));

    remember_error(s, gsp_nixie_act_mercury_set_visible(ui, s->style.mercury_glow));
    remember_error(s, gsp_nixie_act_flicker_set_visible(ui, s->style.flicker));

    remember_error(s, gsp_nixie_act_bright_low_set_visible(ui, s->brightness_level == 0U));
    remember_error(s, gsp_nixie_act_bright_mid_set_visible(ui, s->brightness_level == 1U));
    remember_error(s, gsp_nixie_act_bright_high_set_visible(ui, s->brightness_level == 2U));

    sync_pomo_ui(s);
}

static const char *rssi_label_cn(int8_t rssi)
{
    if (rssi >= -55) return "强";
    if (rssi >= -68) return "良";
    if (rssi >= -78) return "中";
    return "弱";
}

static void sync_wifi_ui(struct app_nixie *s)
{
    esp_gsp_handle_t ui = s->ui;
    const app_wifi_snapshot_t *w = &s->wifi_snap;

    const bool is_ok = (w->state == APP_WIFI_CONNECTED);
    const bool is_busy = (w->state == APP_WIFI_CONNECTING || w->state == APP_WIFI_SCANNING || w->scanning);
    const bool is_idle = (!is_ok && !is_busy);

    remember_error(s, gsp_nixie_wifi_led_ok_set_visible(ui, is_ok));
    remember_error(s, gsp_nixie_wifi_led_busy_set_visible(ui, !is_ok && is_busy));
    remember_error(s, gsp_nixie_wifi_led_idle_set_visible(ui, is_idle));

    char title_buf[96];
    char sub_buf[128];
    if (w->state == APP_WIFI_CONNECTED) {
        snprintf(title_buf, sizeof(title_buf), "已连接 · %s", w->current_ssid);
        if (w->ntp_synced && w->last_sync_epoch >= NIXIE_MIN_VALID_EPOCH) {
            int64_t day_sec = (w->last_sync_epoch + NIXIE_TZ_OFFSET_SEC) % 86400LL;
            if (day_sec < 0) day_sec += 86400LL;
            unsigned sh = (unsigned)((day_sec / 3600LL) % 24LL);
            unsigned sm = (unsigned)((day_sec / 60LL) % 60LL);
            snprintf(sub_buf, sizeof(sub_buf), "已校时 %02u:%02u · %s", sh, sm, w->ip_str);
        } else if (w->ip_str[0]) {
            snprintf(sub_buf, sizeof(sub_buf), "正在校时 · %s", w->ip_str);
        } else {
            snprintf(sub_buf, sizeof(sub_buf), "%s", w->status_note);
        }
        remember_error(s, gsp_nixie_wifi_act_label_set_text(ui, "立即校时"));
    } else if (w->state == APP_WIFI_CONNECTING) {
        snprintf(title_buf, sizeof(title_buf), "连接中 · %s", w->current_ssid);
        snprintf(sub_buf, sizeof(sub_buf), "%s", w->status_note[0] ? w->status_note : "正在连接...");
        remember_error(s, gsp_nixie_wifi_act_label_set_text(ui, "连接中"));
    } else if (w->state == APP_WIFI_SCANNING) {
        snprintf(title_buf, sizeof(title_buf), "正在扫描附近网络");
        snprintf(sub_buf, sizeof(sub_buf), "%s", w->status_note[0] ? w->status_note : "请稍候...");
        remember_error(s, gsp_nixie_wifi_act_label_set_text(ui, "扫描网络"));
    } else if (w->state == APP_WIFI_ERROR) {
        snprintf(title_buf, sizeof(title_buf), "连接失败 · %s", w->current_ssid[0] ? w->current_ssid : "Wi-Fi");
        snprintf(sub_buf, sizeof(sub_buf), "%s", w->status_note[0] ? w->status_note : "请检查密码后重试");
        remember_error(s, gsp_nixie_wifi_act_label_set_text(ui, w->has_saved ? "快速重连" : "扫描网络"));
    } else {
        snprintf(title_buf, sizeof(title_buf), "未连接 Wi-Fi");
        snprintf(sub_buf, sizeof(sub_buf), "%s", w->status_note[0] ? w->status_note : "连接后自动网络校时");
        remember_error(s, gsp_nixie_wifi_act_label_set_text(ui, w->has_saved ? "快速重连" : "扫描网络"));
    }

    remember_error(s, gsp_nixie_wifi_title_val_set_text(ui, title_buf));
    remember_error(s, gsp_nixie_wifi_sub_val_set_text(ui, sub_buf));
    remember_error(s, gsp_nixie_wifi_disc_grp_set_visible(ui, is_ok || w->state == APP_WIFI_CONNECTING));
    remember_error(s, gsp_nixie_wifi_scan_label_set_text(ui, w->scanning ? "扫描中" : "刷新"));

    const uint32_t total_pages = (w->ap_count > 0U) ? ((w->ap_count + 3U) / 4U) : 1U;
    if (s->wifi_list_page >= total_pages) {
        s->wifi_list_page = (uint8_t)(total_pages - 1U);
    }
    char pbuf[24];
    snprintf(pbuf, sizeof(pbuf), "%u/%u",
             (unsigned)((s->wifi_list_page + 1U) % 100U),
             (unsigned)(total_pages % 100U));
    remember_error(s, gsp_nixie_wifi_pager_val_set_text(ui, pbuf));
    remember_error(s, gsp_nixie_wifi_empty_lbl_set_visible(ui, w->ap_count == 0U));

    for (uint32_t slot = 0; slot < 4U; ++slot) {
        const uint32_t idx = (uint32_t)s->wifi_list_page * 4U + slot;
        const bool visible = (idx < w->ap_count);
        bool active = false;
        const char *ssid_txt = "";
        char meta_buf[32] = "";

        if (visible) {
            const app_wifi_ap_t *ap = &w->aps[idx];
            ssid_txt = ap->ssid;
            const bool same_cur = (w->current_ssid[0] != '\0' && strcmp(ap->ssid, w->current_ssid) == 0);
            if (is_ok && same_cur) {
                active = true;
                snprintf(meta_buf, sizeof(meta_buf), "已连接");
            } else if (w->state == APP_WIFI_CONNECTING && same_cur) {
                active = true;
                snprintf(meta_buf, sizeof(meta_buf), "连接中");
            } else {
                snprintf(meta_buf, sizeof(meta_buf), "%s · %s",
                         ap->secured ? "加密" : "开放",
                         rssi_label_cn(ap->rssi));
            }
        }

        if (slot == 0U) {
            remember_error(s, gsp_nixie_wifi_row_0_set_visible(ui, visible));
            remember_error(s, gsp_nixie_wifi_row_0_act_set_visible(ui, active));
            if (visible) {
                remember_error(s, gsp_nixie_wifi_row_0_ssid_set_text(ui, ssid_txt));
                remember_error(s, gsp_nixie_wifi_row_0_meta_set_text(ui, meta_buf));
            }
        } else if (slot == 1U) {
            remember_error(s, gsp_nixie_wifi_row_1_set_visible(ui, visible));
            remember_error(s, gsp_nixie_wifi_row_1_act_set_visible(ui, active));
            if (visible) {
                remember_error(s, gsp_nixie_wifi_row_1_ssid_set_text(ui, ssid_txt));
                remember_error(s, gsp_nixie_wifi_row_1_meta_set_text(ui, meta_buf));
            }
        } else if (slot == 2U) {
            remember_error(s, gsp_nixie_wifi_row_2_set_visible(ui, visible));
            remember_error(s, gsp_nixie_wifi_row_2_act_set_visible(ui, active));
            if (visible) {
                remember_error(s, gsp_nixie_wifi_row_2_ssid_set_text(ui, ssid_txt));
                remember_error(s, gsp_nixie_wifi_row_2_meta_set_text(ui, meta_buf));
            }
        } else {
            remember_error(s, gsp_nixie_wifi_row_3_set_visible(ui, visible));
            remember_error(s, gsp_nixie_wifi_row_3_act_set_visible(ui, active));
            if (visible) {
                remember_error(s, gsp_nixie_wifi_row_3_ssid_set_text(ui, ssid_txt));
                remember_error(s, gsp_nixie_wifi_row_3_meta_set_text(ui, meta_buf));
            }
        }
    }
    s->wifi_ui_dirty = false;
}

static void open_wifi_keyboard(struct app_nixie *s, const char *ssid)
{
    if (!ssid || !ssid[0]) return;
    snprintf(s->wifi_target_ssid, sizeof(s->wifi_target_ssid), "%s", ssid);
    memset(s->wifi_pass_buf, 0, sizeof(s->wifi_pass_buf));
    s->wifi_kb_open = true;
    remember_error(s, gsp_nixie_wifi_kb_ssid_set_text(s->ui, s->wifi_target_ssid));
    remember_error(s, gsp_nixie_wifi_pass_val_set_text(s->ui, ""));
    remember_error(s, gsp_nixie_wifi_kb_hint_set_text(s->ui, "输入密码后点「连接」或键盘「确定」"));
    (void)esp_gsp_set_cursor(s->ui, GSP_NIXIE_BIND_WIFI_PASS_VAL);
    remember_error(s, gsp_nixie_wifi_kb_modal_set_visible(s->ui, true));
}

static void close_wifi_keyboard(struct app_nixie *s)
{
    s->wifi_kb_open = false;
    memset(s->wifi_pass_buf, 0, sizeof(s->wifi_pass_buf));
    (void)esp_gsp_set_cursor(s->ui, ESP_GSP_NO_CURSOR);
    remember_error(s, gsp_nixie_wifi_pass_val_set_text(s->ui, ""));
    remember_error(s, gsp_nixie_wifi_kb_modal_set_visible(s->ui, false));
}

static void submit_wifi_keyboard(struct app_nixie *s)
{
    if (!s->wifi_kb_open) return;
    const size_t len = strlen(s->wifi_pass_buf);
    if (len < 8U || len > 63U) {
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
        remember_error(s, gsp_nixie_wifi_kb_hint_set_text(s->ui, "密码长度需为 8~63 位字符"));
        return;
    }
    char pass_copy[65];
    snprintf(pass_copy, sizeof(pass_copy), "%s", s->wifi_pass_buf);
    close_wifi_keyboard(s);
    nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
    app_wifi_time_connect(s->wifi_target_ssid, pass_copy);
    memset(pass_copy, 0, sizeof(pass_copy));
    s->wifi_ui_dirty = true;
}

static void handle_wifi_kb_key(struct app_nixie *s, uint32_t key_arg)
{
    if (!s->wifi_kb_open) return;
    if (key_arg == 0x0DU || key_arg == 0x0AU || key_arg == 0U) {
        submit_wifi_keyboard(s);
        return;
    }
    size_t len = strlen(s->wifi_pass_buf);
    if (key_arg == 0x08U || key_arg == 0x7FU) {
        if (len > 0U) {
            s->wifi_pass_buf[len - 1U] = '\0';
            remember_error(s, gsp_nixie_wifi_pass_val_set_text(s->ui, s->wifi_pass_buf));
        }
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
        return;
    }
    if (key_arg >= 0x20U && key_arg <= 0x7EU && len < 63U) {
        s->wifi_pass_buf[len] = (char)key_arg;
        s->wifi_pass_buf[len + 1U] = '\0';
        remember_error(s, gsp_nixie_wifi_pass_val_set_text(s->ui, s->wifi_pass_buf));
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
    }
}

static void sync_time_labels(struct app_nixie *s, uint8_t h, uint8_t m)
{
    char buf[4];
    snprintf(buf, sizeof(buf), "%02u", (unsigned)h);
    remember_error(s, gsp_nixie_time_hour_val_set_text(s->ui, buf));
    snprintf(buf, sizeof(buf), "%02u", (unsigned)m);
    remember_error(s, gsp_nixie_time_min_val_set_text(s->ui, buf));
    s->last_hours = h;
    s->last_minutes = m;
    s->time_labels_dirty = false;
}

static void fire_worldline_jump(struct app_nixie *s)
{
    /* First trigger lands on iconic Steins;Gate 1.048, then randomizes across canon worldlines. */
    uint32_t idx = 0U;
    if (s->worldline_seq > 0U) {
        idx = random_u32(s->worldline_seq) % (uint32_t)WORLDLINE_COUNT;
    }
    s->worldline_seq++;

    nixie_haptics_play(NIXIE_HAPTIC_SLOT);
    if (s->active_page != PAGE_CLOCK) {
        remember_error(s, esp_gsp_page_flow_set_page(s->ui, GSP_NIXIE_OBJ_KEY_PAGES, PAGE_CLOCK, true));
        s->active_page = PAGE_CLOCK;
    }
    nixie_renderer_trigger_worldline(s->renderer, STEINS_WORLDLINES[idx], 3400U);
    s->force_clock_redraw = true;
}

static void tick_cb(esp_gsp_handle_t ui, void *ctx)
{
    struct app_nixie *s = ctx;
    if (!s || !s->renderer) return;

    const uint32_t now_ms = monotonic_ms();

    /* Poll IMU shake or remote RPC worldline request safely on the UI thread. */
    if (!s->wifi_kb_open &&
        (app_imu_shake_consume() || atomic_exchange(&s->external_worldline_req, false))) {
        fire_worldline_jump(s);
    }

    /* Consume SNTP time sync completion: clear manual offset and refresh clock immediately. */
    if (app_wifi_time_consume_synced()) {
        s->manual_offset_sec = 0;
        s->time_labels_dirty = true;
        s->force_clock_redraw = true;
        s->wifi_ui_dirty = true;
        save_settings_nvs(s);
        nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
    }

    uint16_t cur_page = s->active_page;
    if (esp_gsp_page_flow_get_page(ui, GSP_NIXIE_OBJ_KEY_PAGES, &cur_page) == ESP_GSP_OK) {
        if (cur_page != s->active_page) {
            s->active_page = (uint8_t)cur_page;
            if (s->active_page == PAGE_CLOCK) {
                s->force_clock_redraw = true;
            } else if (s->active_page == PAGE_WIFI) {
                s->wifi_ui_dirty = true;
                if (!s->wifi_auto_scanned && s->wifi_snap.ready &&
                    s->wifi_snap.ap_count == 0U && !s->wifi_snap.scanning &&
                    s->wifi_snap.state != APP_WIFI_CONNECTING) {
                    s->wifi_auto_scanned = true;
                    app_wifi_time_request_scan();
                }
            }
        }
    }

    /* Poll Wi-Fi state every ~200ms and update bindings only on change. */
    if (s->wifi_ui_dirty || (now_ms - s->wifi_last_poll_ms) >= 200U) {
        s->wifi_last_poll_ms = now_ms;
        app_wifi_snapshot_t next_wf;
        app_wifi_time_get_snapshot(&next_wf);
        if (s->wifi_ui_dirty || memcmp(&next_wf, &s->wifi_snap, sizeof(next_wf)) != 0) {
            s->wifi_snap = next_wf;
            sync_wifi_ui(s);
        }
        if (s->active_page == PAGE_WIFI && !s->wifi_auto_scanned &&
            s->wifi_snap.ready && s->wifi_snap.ap_count == 0U &&
            !s->wifi_snap.scanning && s->wifi_snap.state != APP_WIFI_CONNECTING) {
            s->wifi_auto_scanned = true;
            app_wifi_time_request_scan();
        }
    }

    /* Advance Pomodoro countdown */
    if (s->pomo_state == POMO_RUNNING) {
        const uint32_t elapsed = (s->pomo_last_ms != 0U && now_ms > s->pomo_last_ms)
            ? (now_ms - s->pomo_last_ms) : 0U;
        s->pomo_last_ms = now_ms;
        if (elapsed >= s->pomo_remain_ms) {
            s->pomo_remain_ms = 0U;
            s->pomo_state = POMO_DONE;
            /* 4 strong, unmistakable 260ms coin-motor pulses on Pomodoro finish! */
            s->pomo_alarm_pulses = 4U;
            s->pomo_next_alarm_ms = now_ms;
            sync_pomo_ui(s);
            s->force_clock_redraw = true;
        } else {
            s->pomo_remain_ms -= elapsed;
            const uint32_t disp_sec = (s->pomo_remain_ms + 999U) / 1000U;
            if (disp_sec != s->pomo_last_disp_sec) {
                sync_pomo_ui(s);
            }
        }
    } else {
        s->pomo_last_ms = now_ms;
    }

    /* Distinct 4-pulse full-strength haptic alarm when Pomodoro completes */
    if (s->pomo_alarm_pulses > 0U && now_ms >= s->pomo_next_alarm_ms) {
        nixie_haptics_play(NIXIE_HAPTIC_ALARM);
        s->pomo_alarm_pulses--;
        s->pomo_next_alarm_ms = now_ms + 480U;
    }

    uint8_t h = 0, m = 0;
    float sec_f = 0.0f;
    compute_display_time(s, now_ms, &h, &m, &sec_f);

    if (s->time_labels_dirty || h != s->last_hours || m != s->last_minutes) {
        sync_time_labels(s, h, m);
    }

    const bool pomo_on_tubes = (s->pomo_state != POMO_IDLE);
    uint8_t left_val = h;
    uint8_t right_val = m;
    float prog = 0.0f;
    if (pomo_on_tubes) {
        const uint32_t disp_sec = (s->pomo_remain_ms + 999U) / 1000U;
        left_val = (uint8_t)((disp_sec / 60U) % 100U);
        right_val = (uint8_t)(disp_sec % 60U);
        prog = (s->pomo_total_ms > 0U)
            ? ((float)s->pomo_remain_ms / (float)s->pomo_total_ms)
            : 0.0f;
    }

    nixie_renderer_set_pomodoro_visual(
        s->renderer,
        pomo_on_tubes,
        s->pomo_state == POMO_PAUSED,
        s->pomo_state == POMO_DONE,
        prog);

    const bool clock_visible = (s->active_page == PAGE_CLOCK && !s->wifi_kb_open);
    nixie_renderer_tick(s->renderer, now_ms, left_val, right_val, sec_f,
                        clock_visible, s->force_clock_redraw);
    s->force_clock_redraw = false;
}

static void on_ui_event(esp_gsp_handle_t ui, const esp_gsp_event_t *event, void *ctx)
{
    struct app_nixie *s = ctx;
    if (!s || !event) return;

    bool style_changed = false;
    bool settings_changed = false;

    /* Wi-Fi Password Keyboard Modal Controls (consume first while open) */
    if (gsp_nixie_event_is_wifi_kb_cancel(event)) {
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
        close_wifi_keyboard(s);
        return;
    } else if (gsp_nixie_event_is_wifi_kb_submit(event)) {
        submit_wifi_keyboard(s);
        return;
    } else if (gsp_nixie_event_is_wifi_kb_key(event)) {
        handle_wifi_kb_key(s, event->arg);
        return;
    }

    if (gsp_nixie_event_is_clock_tap(event)) {
        if (s->pomo_state == POMO_RUNNING) {
            s->pomo_state = POMO_PAUSED;
            nixie_haptics_play(NIXIE_HAPTIC_TAP);
            sync_pomo_ui(s);
            s->force_clock_redraw = true;
        } else if (s->pomo_state == POMO_PAUSED) {
            s->pomo_state = POMO_RUNNING;
            s->pomo_last_ms = monotonic_ms();
            nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
            sync_pomo_ui(s);
            s->force_clock_redraw = true;
        } else if (s->pomo_state == POMO_DONE) {
            s->pomo_state = POMO_IDLE;
            s->pomo_remain_ms = s->pomo_total_ms;
            s->pomo_alarm_pulses = 0U;
            nixie_haptics_play(NIXIE_HAPTIC_TAP);
            sync_pomo_ui(s);
            s->force_clock_redraw = true;
        } else {
            nixie_haptics_play(NIXIE_HAPTIC_SLOT);
            nixie_renderer_trigger_slot(s->renderer);
            s->force_clock_redraw = true;
        }
        return;
    }

    /* Pomodoro Page Controls */
    if (gsp_nixie_event_is_pomo_5m(event) ||
        gsp_nixie_event_is_pomo_25m(event) ||
        gsp_nixie_event_is_pomo_45m(event)) {
        uint8_t idx = 1U;
        if (gsp_nixie_event_is_pomo_5m(event)) idx = 0U;
        else if (gsp_nixie_event_is_pomo_45m(event)) idx = 2U;
        s->pomo_preset_idx = idx;
        s->pomo_total_ms = POMO_PRESETS_SEC[idx] * 1000U;
        s->pomo_remain_ms = s->pomo_total_ms;
        s->pomo_state = POMO_IDLE;
        s->pomo_alarm_pulses = 0U;
        nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
        sync_pomo_ui(s);
        save_settings_nvs(s);
        s->force_clock_redraw = true;
        return;
    } else if (gsp_nixie_event_is_pomo_toggle(event)) {
        if (s->pomo_state == POMO_IDLE || s->pomo_state == POMO_DONE) {
            s->pomo_total_ms = POMO_PRESETS_SEC[s->pomo_preset_idx] * 1000U;
            s->pomo_remain_ms = s->pomo_total_ms;
            s->pomo_state = POMO_RUNNING;
            s->pomo_last_ms = monotonic_ms();
            s->pomo_alarm_pulses = 0U;
            nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
            sync_pomo_ui(s);
            remember_error(s, esp_gsp_page_flow_set_page(ui, GSP_NIXIE_OBJ_KEY_PAGES, PAGE_CLOCK, true));
            s->active_page = PAGE_CLOCK;
            s->force_clock_redraw = true;
        } else if (s->pomo_state == POMO_RUNNING) {
            s->pomo_state = POMO_PAUSED;
            nixie_haptics_play(NIXIE_HAPTIC_TAP);
            sync_pomo_ui(s);
        } else if (s->pomo_state == POMO_PAUSED) {
            s->pomo_state = POMO_RUNNING;
            s->pomo_last_ms = monotonic_ms();
            nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
            sync_pomo_ui(s);
            remember_error(s, esp_gsp_page_flow_set_page(ui, GSP_NIXIE_OBJ_KEY_PAGES, PAGE_CLOCK, true));
            s->active_page = PAGE_CLOCK;
            s->force_clock_redraw = true;
        }
        return;
    } else if (gsp_nixie_event_is_pomo_reset(event)) {
        s->pomo_state = POMO_IDLE;
        s->pomo_total_ms = POMO_PRESETS_SEC[s->pomo_preset_idx] * 1000U;
        s->pomo_remain_ms = s->pomo_total_ms;
        s->pomo_alarm_pulses = 0U;
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
        sync_pomo_ui(s);
        s->force_clock_redraw = true;
        return;
    }

    /* Style Page Controls */
    if (gsp_nixie_event_is_theme_r1999(event)) {
        s->style.theme = NIXIE_THEME_R1999;
        s->style.font = NIXIE_FONT_R1999;
        style_changed = true;
    } else if (gsp_nixie_event_is_theme_steins(event)) {
        s->style.theme = NIXIE_THEME_STEINS;
        s->style.font = NIXIE_FONT_STEINS;
        style_changed = true;
    } else if (gsp_nixie_event_is_theme_classic(event)) {
        s->style.theme = NIXIE_THEME_CLASSIC;
        s->style.font = NIXIE_FONT_IN18;
        style_changed = true;
    } else if (gsp_nixie_event_is_layout_console(event)) {
        s->style.layout = NIXIE_LAYOUT_CONSOLE;
        style_changed = true;
    } else if (gsp_nixie_event_is_layout_matrix(event)) {
        s->style.layout = NIXIE_LAYOUT_MATRIX;
        style_changed = true;
    } else if (gsp_nixie_event_is_font_r1999(event)) {
        s->style.font = NIXIE_FONT_R1999;
        style_changed = true;
    } else if (gsp_nixie_event_is_font_steins(event)) {
        s->style.font = NIXIE_FONT_STEINS;
        style_changed = true;
    } else if (gsp_nixie_event_is_font_in18(event)) {
        s->style.font = NIXIE_FONT_IN18;
        style_changed = true;
    } else if (gsp_nixie_event_is_toggle_mercury(event)) {
        s->style.mercury_glow = !s->style.mercury_glow;
        style_changed = true;
    } else if (gsp_nixie_event_is_toggle_flicker(event)) {
        s->style.flicker = !s->style.flicker;
        style_changed = true;
    } else if (gsp_nixie_event_is_run_worldline_demo(event)) {
        fire_worldline_jump(s);
        return;
    } else if (gsp_nixie_event_is_wifi_scan(event)) {
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
        s->wifi_list_page = 0U;
        app_wifi_time_request_scan();
        s->wifi_ui_dirty = true;
        return;
    } else if (gsp_nixie_event_is_wifi_action(event)) {
        nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
        if (s->wifi_snap.state == APP_WIFI_CONNECTED) {
            app_wifi_time_sync_now();
        } else if (s->wifi_snap.has_saved && s->wifi_snap.state != APP_WIFI_CONNECTING) {
            app_wifi_time_reconnect_saved();
        } else if (s->wifi_snap.state != APP_WIFI_CONNECTING) {
            app_wifi_time_request_scan();
        }
        s->wifi_ui_dirty = true;
        return;
    } else if (gsp_nixie_event_is_wifi_disconnect(event)) {
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
        app_wifi_time_disconnect();
        s->wifi_ui_dirty = true;
        return;
    } else if (gsp_nixie_event_is_wifi_page_prev(event)) {
        if (s->wifi_list_page > 0U) {
            s->wifi_list_page--;
            nixie_haptics_play(NIXIE_HAPTIC_TAP);
            sync_wifi_ui(s);
        }
        return;
    } else if (gsp_nixie_event_is_wifi_page_next(event)) {
        const uint32_t total_pages = (s->wifi_snap.ap_count > 0U) ? ((s->wifi_snap.ap_count + 3U) / 4U) : 1U;
        if ((uint32_t)(s->wifi_list_page + 1U) < total_pages) {
            s->wifi_list_page++;
            nixie_haptics_play(NIXIE_HAPTIC_TAP);
            sync_wifi_ui(s);
        }
        return;
    } else if (gsp_nixie_event_is_wifi_row_0(event) ||
               gsp_nixie_event_is_wifi_row_1(event) ||
               gsp_nixie_event_is_wifi_row_2(event) ||
               gsp_nixie_event_is_wifi_row_3(event)) {
        uint32_t slot = 0U;
        if (gsp_nixie_event_is_wifi_row_1(event)) slot = 1U;
        else if (gsp_nixie_event_is_wifi_row_2(event)) slot = 2U;
        else if (gsp_nixie_event_is_wifi_row_3(event)) slot = 3U;
        const uint32_t idx = (uint32_t)s->wifi_list_page * 4U + slot;
        if (idx < s->wifi_snap.ap_count) {
            const app_wifi_ap_t *ap = &s->wifi_snap.aps[idx];
            nixie_haptics_play(NIXIE_HAPTIC_TAP);
            if (!ap->secured) {
                app_wifi_time_connect(ap->ssid, "");
                s->wifi_ui_dirty = true;
            } else {
                open_wifi_keyboard(s, ap->ssid);
            }
        }
        return;
    } else if (gsp_nixie_event_is_hour_up(event)) {
        s->manual_offset_sec = (s->manual_offset_sec + 3600) % 86400;
        s->time_labels_dirty = true;
        s->force_clock_redraw = true;
        settings_changed = true;
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
    } else if (gsp_nixie_event_is_hour_down(event)) {
        s->manual_offset_sec = (s->manual_offset_sec - 3600) % 86400;
        s->time_labels_dirty = true;
        s->force_clock_redraw = true;
        settings_changed = true;
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
    } else if (gsp_nixie_event_is_min_up(event)) {
        s->manual_offset_sec = (s->manual_offset_sec + 60) % 86400;
        s->time_labels_dirty = true;
        s->force_clock_redraw = true;
        settings_changed = true;
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
    } else if (gsp_nixie_event_is_min_down(event)) {
        s->manual_offset_sec = (s->manual_offset_sec - 60) % 86400;
        s->time_labels_dirty = true;
        s->force_clock_redraw = true;
        settings_changed = true;
        nixie_haptics_play(NIXIE_HAPTIC_TAP);
    } else if (gsp_nixie_event_is_bright_low(event)) {
        s->brightness_level = 0U;
        apply_hardware_brightness(0U);
        settings_changed = true;
        nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
    } else if (gsp_nixie_event_is_bright_mid(event)) {
        s->brightness_level = 1U;
        apply_hardware_brightness(1U);
        settings_changed = true;
        nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
    } else if (gsp_nixie_event_is_bright_high(event)) {
        s->brightness_level = 2U;
        apply_hardware_brightness(2U);
        settings_changed = true;
        nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
    } else {
        return;
    }

    if (style_changed) {
        nixie_haptics_play(NIXIE_HAPTIC_SWITCH);
        nixie_renderer_set_style(s->renderer, &s->style);
        s->force_clock_redraw = true;
        settings_changed = true;
    }

    if (settings_changed) {
        sync_menu_ui(s);
        if (s->time_labels_dirty) {
            uint8_t h = 0, m = 0;
            float sf = 0.0f;
            compute_display_time(s, monotonic_ms(), &h, &m, &sf);
            sync_time_labels(s, h, m);
        }
        save_settings_nvs(s);
    }
}

esp_gsp_err_t app_nixie_create(esp_gsp_handle_t ui, app_nixie_handle_t *out_handle)
{
    if (!ui || !out_handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_nixie *s = calloc(1, sizeof(*s));
    if (!s) return ESP_GSP_ERR_NO_MEM;

    s->ui = ui;
    s->boot_ms = monotonic_ms();
    s->style = (nixie_style_t){
        .theme = NIXIE_THEME_R1999,
        .layout = NIXIE_LAYOUT_CONSOLE,
        .font = NIXIE_FONT_R1999,
        .mercury_glow = true,
        .flicker = true,
    };
    s->brightness_level = 1U;
    s->pomo_preset_idx = 1U; /* Default 25 minutes */
    s->active_page = PAGE_CLOCK;
    s->time_labels_dirty = true;
    s->force_clock_redraw = true;
    atomic_init(&s->external_worldline_req, false);

    load_settings_nvs(s);
    s->pomo_total_ms = POMO_PRESETS_SEC[s->pomo_preset_idx] * 1000U;
    s->pomo_remain_ms = s->pomo_total_ms;
    s->pomo_state = POMO_IDLE;

    nixie_haptics_init();
    app_imu_shake_init();
    app_wifi_time_init();
    apply_hardware_brightness(s->brightness_level);

    esp_gsp_err_t err = nixie_renderer_create(
        ui, GSP_NIXIE_BIND_NIXIE_CANVAS, &s->style, &s->renderer);
    if (err != ESP_GSP_OK) {
        app_wifi_time_deinit();
        app_imu_shake_deinit();
        free(s);
        return err;
    }

    sync_menu_ui(s);
    app_wifi_time_get_snapshot(&s->wifi_snap);
    sync_wifi_ui(s);
    remember_error(s, esp_gsp_page_flow_set_page(ui, GSP_NIXIE_OBJ_KEY_PAGES, PAGE_CLOCK, false));

    uint8_t h = 0, m = 0;
    float sf = 0.0f;
    compute_display_time(s, s->boot_ms, &h, &m, &sf);
    sync_time_labels(s, h, m);
    nixie_renderer_tick(s->renderer, s->boot_ms, h, m, sf, true, true);

    s->tick_timer = esp_gsp_timer_create(ui, NIXIE_TICK_MS, tick_cb, s);
    if (!s->tick_timer) {
        nixie_renderer_destroy(&s->renderer);
        app_wifi_time_deinit();
        app_imu_shake_deinit();
        free(s);
        return ESP_GSP_ERR_NO_MEM;
    }

    err = esp_gsp_on_event(ui, on_ui_event, s);
    if (err != ESP_GSP_OK) {
        (void)esp_gsp_timer_delete(ui, s->tick_timer);
        nixie_renderer_destroy(&s->renderer);
        app_wifi_time_deinit();
        app_imu_shake_deinit();
        free(s);
        return err;
    }

    *out_handle = s;
    return ESP_GSP_OK;
}

void app_nixie_notify_time_synced(app_nixie_handle_t s)
{
    if (!s) return;
    s->manual_offset_sec = 0;
    s->time_labels_dirty = true;
    s->force_clock_redraw = true;
    save_settings_nvs(s);
}

void app_nixie_trigger_worldline(app_nixie_handle_t s)
{
    if (!s) return;
    atomic_store(&s->external_worldline_req, true);
}

esp_gsp_err_t app_nixie_read(app_nixie_handle_t s, app_nixie_snapshot_t *out)
{
    if (!s || !out) return ESP_GSP_ERR_INVALID_ARG;
    *out = (app_nixie_snapshot_t){
        .theme = (uint8_t)s->style.theme,
        .layout = (uint8_t)s->style.layout,
        .font = (uint8_t)s->style.font,
        .mercury_glow = s->style.mercury_glow,
        .flicker = s->style.flicker,
        .brightness_level = s->brightness_level,
        .hours = s->last_hours,
        .minutes = s->last_minutes,
        .active_page = s->active_page,
        .last_error = s->last_error,
    };
    return ESP_GSP_OK;
}

esp_gsp_err_t app_nixie_destroy(app_nixie_handle_t *handle)
{
    if (!handle) return ESP_GSP_ERR_INVALID_ARG;
    struct app_nixie *s = *handle;
    if (!s) return ESP_GSP_OK;

    (void)esp_gsp_on_event(s->ui, NULL, NULL);
    if (s->tick_timer) {
        (void)esp_gsp_timer_delete(s->ui, s->tick_timer);
        s->tick_timer = NULL;
    }
    nixie_renderer_destroy(&s->renderer);
    app_wifi_time_deinit();
    app_imu_shake_deinit();
    nixie_haptics_deinit();
    free(s);
    *handle = NULL;
    return ESP_GSP_OK;
}
