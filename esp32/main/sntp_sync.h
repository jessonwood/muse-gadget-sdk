/*
 * Wi-Fi SNTP time synchronization feeding muse_clock.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start background SNTP sync (idempotent). Feeds muse_clock_set() on sync. */
void sntp_sync_start(void);

/* Update local UTC offset (in minutes, e.g. +480 for UTC+8) from weather API
 * and persist in muse_clock NVS. */
void sntp_sync_update_tz(int16_t offset_min);

#ifdef __cplusplus
}
#endif
