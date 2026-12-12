/*
 * Integrated idle watch face (time, Chinese date/weekday, weather capsule)
 * for round/large LVGL screens (e.g. Waveshare 1.75C 466x466 AMOLED).
 */
#include "muse_watchface.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_timer.h"
#include "sdkconfig.h"

#include "muse_clock.h"
#include "muse_link.h"

LV_FONT_DECLARE(muse_font_time_466)
#if CONFIG_MUSE_CJK_FONT_NOTO
LV_FONT_DECLARE(muse_font_cjk_noto_16)
#elif CONFIG_MUSE_CJK_FONT
LV_FONT_DECLARE(muse_font_cjk_16)
#endif

/* Crisp 4-bpp Montserrat-16 for digits/ASCII/°/• falling back to Noto CJK 16. */
const lv_font_t *muse_watchface_cjk_font(void)
{
    static lv_font_t font;
    if (!font.get_glyph_dsc) {
        font = lv_font_montserrat_16;
#if CONFIG_MUSE_CJK_FONT_NOTO
        font.fallback = &muse_font_cjk_noto_16;
#elif CONFIG_MUSE_CJK_FONT
        font.fallback = &muse_font_cjk_16;
#endif
    }
    return &font;
}

static lv_obj_t *s_root;
static lv_obj_t *s_time_lbl;
static lv_obj_t *s_date_lbl;
static lv_obj_t *s_pill;
static lv_obj_t *s_dot;
static lv_obj_t *s_weather_lbl;

static int s_w, s_h;
static bool s_visible;
static int s_last_min = -1;
static int s_shift_idx = 0;
static int s_dx = 0, s_dy = 0;
static int64_t s_tap_feedback_until = 0;

static struct {
    bool down;
    lv_point_t start;
} s_pill_touch;

/* 9-point gentle +/-2 px pixel-shift cycle for USB always-on AMOLED burn-in protection. */
static const int8_t SHIFT_X[9] = { 0,  2,  2,  0, -2, -2, -2,  0,  2 };
static const int8_t SHIFT_Y[9] = { 0,  0,  2,  2,  2,  0, -2, -2, -2 };

static const char *const WEEKDAY_ZH[7] = {
    "周日", "周一", "周二", "周三", "周四", "周五", "周六"
};

const char *muse_weather_code_zh(int code)
{
    if (code == 0) return "晴";
    if (code == 1) return "晴间多云";
    if (code == 2) return "多云";
    if (code == 3) return "阴";
    if (code == 45 || code == 48) return "雾";
    if (code >= 51 && code <= 55) return "毛毛雨";
    if (code == 56 || code == 57) return "冻毛毛雨";
    if (code == 61) return "小雨";
    if (code == 63) return "中雨";
    if (code == 65) return "大雨";
    if (code == 66 || code == 67) return "冻雨";
    if (code == 71) return "小雪";
    if (code == 73) return "中雪";
    if (code == 75 || code == 77) return "大雪";
    if (code >= 80 && code <= 82) return "阵雨";
    if (code == 85 || code == 86) return "阵雪";
    if (code >= 95 && code <= 99) return "雷阵雨";
    return "多云";
}

static uint32_t weather_color(int code)
{
    if (code == 0 || code == 1) return 0xffd166;       /* warm sun gold */
    if (code == 2 || code == 3) return 0xa6b8d4;       /* soft cloud silver-blue */
    if (code == 45 || code == 48) return 0x9aa5b4;     /* mist gray */
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return 0x5cc8ff; /* rain cyan-blue */
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return 0xe2f3ff;   /* snow ice white */
    if (code >= 95) return 0xc084fc;                   /* storm violet */
    return 0xa77dff;
}

static void on_pill_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (code == LV_EVENT_PRESSED) {
        s_pill_touch.down = true;
        s_pill_touch.start = pt;
    } else if (code == LV_EVENT_RELEASED) {
        if (s_pill_touch.down) {
            int dx = abs((int)pt.x - (int)s_pill_touch.start.x);
            int dy = abs((int)pt.y - (int)s_pill_touch.start.y);
            s_pill_touch.down = false;
            /* Short tap only: drags still bubble to volume swipe / tileview swipe. */
            if (dx < 12 && dy < 12) {
                s_tap_feedback_until = esp_timer_get_time() + 1800000LL;
                muse_link_weather_refresh();
            }
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        s_pill_touch.down = false;
    }
}

void muse_watchface_build(lv_obj_t *parent, int w, int h, const lv_font_t *cjk_font)
{
    s_w = w;
    s_h = h;
    s_visible = false;
    s_last_min = -1;
    s_dx = 0;
    s_dy = 0;

    (void)cjk_font;
    const lv_font_t *ui_font = muse_watchface_cjk_font();

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, w, h);
    lv_obj_align(s_root, LV_ALIGN_CENTER, 0, 0);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);

    int s = w < h ? w : h;
    int time_y = -(s * 24 / 100);   /* ~ -112 on 466 px */
    int date_y = -(s * 10 / 100);   /* ~ -47 on 466 px */
    int pill_y =  (s * 32 / 100);   /* ~ +149 on 466 px */

    s_time_lbl = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_time_lbl, &muse_font_time_466, 0);
    lv_obj_set_style_text_color(s_time_lbl, lv_color_hex(0xf6f4ff), 0);
    lv_obj_set_style_text_letter_space(s_time_lbl, 2, 0);
    lv_label_set_text(s_time_lbl, "--:--");
    lv_obj_align(s_time_lbl, LV_ALIGN_CENTER, 0, time_y);

    s_date_lbl = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_date_lbl, ui_font, 0);
    lv_obj_set_style_text_color(s_date_lbl, lv_color_hex(0xb0a8d0), 0);
    lv_obj_set_style_text_letter_space(s_date_lbl, 1, 0);
    lv_label_set_text(s_date_lbl, "同步时间中...");
    lv_obj_align(s_date_lbl, LV_ALIGN_CENTER, 0, date_y);

    /* Bottom interactive weather capsule pill. */
    s_pill = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_pill);
    lv_obj_set_size(s_pill, LV_SIZE_CONTENT, 40);
    lv_obj_set_style_max_width(s_pill, s * 66 / 100, 0);
    lv_obj_set_style_bg_color(s_pill, lv_color_hex(0x18142c), 0);
    lv_obj_set_style_bg_opa(s_pill, LV_OPA_90, 0);
    lv_obj_set_style_border_color(s_pill, lv_color_hex(0x3a2e68), 0);
    lv_obj_set_style_border_width(s_pill, 1, 0);
    lv_obj_set_style_radius(s_pill, 20, 0);
    lv_obj_set_style_pad_hor(s_pill, 16, 0);
    lv_obj_set_style_pad_ver(s_pill, 8, 0);
    lv_obj_set_flex_flow(s_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_pill, 8, 0);
    lv_obj_remove_flag(s_pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_pill, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(s_pill, on_pill_event, LV_EVENT_ALL, NULL);
    lv_obj_align(s_pill, LV_ALIGN_CENTER, 0, pill_y);

    s_dot = lv_obj_create(s_pill);
    lv_obj_remove_style_all(s_dot);
    lv_obj_set_size(s_dot, 10, 10);
    lv_obj_set_style_radius(s_dot, 5, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(0xffd166), 0);
    lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_dot, LV_OBJ_FLAG_CLICKABLE);

    s_weather_lbl = lv_label_create(s_pill);
    lv_obj_set_style_text_font(s_weather_lbl, ui_font, 0);
    lv_obj_set_style_text_color(s_weather_lbl, lv_color_hex(0xe8e4ff), 0);
    lv_label_set_long_mode(s_weather_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_max_width(s_weather_lbl, s * 52 / 100, 0);
    lv_label_set_text(s_weather_lbl, "天气获取中...");
    lv_obj_remove_flag(s_weather_lbl, LV_OBJ_FLAG_CLICKABLE);
}

bool muse_watchface_tick(bool allow_show, bool usb_powered, int *avatar_px, int *avatar_y, int *shift_x, int *shift_y)
{
    if (!s_root) return false;

    if (!allow_show) {
        if (s_visible) {
            s_visible = false;
            lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        }
        return false;
    }

    if (!s_visible) {
        s_visible = true;
        lv_obj_remove_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_root);
    }

    /* Update time & Chinese date/weekday. */
    struct tm tm_now;
    char tbuf[16];
    char dbuf[48];
    if (muse_clock_local(&tm_now)) {
        snprintf(tbuf, sizeof(tbuf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        int wday = (tm_now.tm_wday >= 0 && tm_now.tm_wday < 7) ? tm_now.tm_wday : 0;
        snprintf(dbuf, sizeof(dbuf), "%d月%d日 %s", tm_now.tm_mon + 1, tm_now.tm_mday, WEEKDAY_ZH[wday]);
        if (tm_now.tm_min != s_last_min) {
            s_last_min = tm_now.tm_min;
            if (usb_powered) {
                s_shift_idx = (s_shift_idx + 1) % 9;
                s_dx = SHIFT_X[s_shift_idx];
                s_dy = SHIFT_Y[s_shift_idx];
                lv_obj_align(s_root, LV_ALIGN_CENTER, s_dx, s_dy);
            } else if (s_dx != 0 || s_dy != 0) {
                s_dx = s_dy = 0;
                lv_obj_align(s_root, LV_ALIGN_CENTER, 0, 0);
            }
        }
    } else {
        strlcpy(tbuf, "--:--", sizeof(tbuf));
        strlcpy(dbuf, "同步时间中...", sizeof(dbuf));
    }
    if (strcmp(lv_label_get_text(s_time_lbl), tbuf) != 0) {
        lv_label_set_text(s_time_lbl, tbuf);
    }
    if (strcmp(lv_label_get_text(s_date_lbl), dbuf) != 0) {
        lv_label_set_text(s_date_lbl, dbuf);
    }

    /* Update weather capsule. */
    muse_weather_info_t w;
    muse_link_weather_get(&w);
    char wbuf[96];
    uint32_t dot_col = 0xa77dff;
    int64_t now_us = esp_timer_get_time();
    if (now_us < s_tap_feedback_until || (w.fetching && !w.valid)) {
        strlcpy(wbuf, "刷新天气中...", sizeof(wbuf));
    } else if (w.valid) {
        int temp_i = (int)lroundf(w.temp_c);
        const char *desc = muse_weather_code_zh(w.weather_code);
        dot_col = weather_color(w.weather_code);
        if (w.city[0]) {
            snprintf(wbuf, sizeof(wbuf), "%d°C %s  %s", temp_i, desc, w.city);
        } else {
            snprintf(wbuf, sizeof(wbuf), "%d°C %s", temp_i, desc);
        }
    } else if (w.status[0] && strcmp(w.status, "Updating...") != 0) {
        strlcpy(wbuf, "点此刷新天气", sizeof(wbuf));
        dot_col = 0x8b84a8;
    } else {
        strlcpy(wbuf, "天气获取中...", sizeof(wbuf));
    }
    if (strcmp(lv_label_get_text(s_weather_lbl), wbuf) != 0) {
        lv_label_set_text(s_weather_lbl, wbuf);
    }
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(dot_col), 0);

    int s = s_w < s_h ? s_w : s_h;
    if (avatar_px) *avatar_px = s * 25 / 100;   /* ~116 px on 466 px */
    if (avatar_y)  *avatar_y  = s * 11 / 100;   /* ~ +51 px below center */
    if (shift_x)   *shift_x   = s_dx;
    if (shift_y)   *shift_y   = s_dy;
    return true;
}
