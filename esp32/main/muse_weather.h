/*
 * Open-Meteo background weather service with NVS city persistence and
 * IP geolocation fallback.
 */
#pragma once

#include <stdbool.h>
#include "sdkconfig.h"
#if CONFIG_MUSE_ENABLED
#include "muse_link.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

void muse_weather_start(void);

#if CONFIG_MUSE_ENABLED
void muse_weather_get(muse_weather_info_t *out);
bool muse_weather_set_city(const char *city);
bool muse_weather_set_coords(double lat, double lon, const char *name);
void muse_weather_refresh(void);
#endif

#ifdef __cplusplus
}
#endif
