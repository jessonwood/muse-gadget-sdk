/*
 * Integrated idle watch face (time, Chinese date/weekday, weather capsule)
 * for round/large LVGL screens (e.g. Waveshare 1.75C 466x466 AMOLED).
 */
#pragma once

#include <stdbool.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build the watch face overlay on `parent` (initially hidden). */
void muse_watchface_build(lv_obj_t *parent, int w, int h, const lv_font_t *cjk_font);

/* Show/hide and refresh time, date, weather, and AMOLED burn-in shift.
 * Returns true if the watch face is currently visible (caller should shrink
 * Muse avatar to `avatar_px` at `avatar_y` and hide the "Ready" state label). */
bool muse_watchface_tick(bool allow_show, bool usb_powered, int *avatar_px, int *avatar_y, int *shift_x, int *shift_y);

/* Human-readable Chinese weather description for an Open-Meteo WMO code. */
const char *muse_weather_code_zh(int wmo_code);

/* Composite Montserrat-16 + CJK-16 font for mixed ASCII/Chinese labels. */
const lv_font_t *muse_watchface_cjk_font(void);

#ifdef __cplusplus
}
#endif
