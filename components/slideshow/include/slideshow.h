#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Number of flash-stored carousel slots. Wire slot numbers (BLE/HTTP) are
 * 1..SLIDESHOW_SLOTS; slot 0 means "show immediately, do not store". */
#define SLIDESHOW_SLOTS 8

/* Locate the "slideshow" data partition and load the slot metadata (a
 * ping-pong header pair, so a power cut mid-write never loses all slots).
 * Must run after app_config_init() and app_display_init(). */
esp_err_t slideshow_init(void);

/* True when the partition was found. All store/show calls fail without it. */
bool slideshow_ready(void);

/* Copy a two-plane frame (length = app_display_plane_bytes() * 2) from the
 * shared staging buffer into flash slot `slot` (0-based). The CRC is computed
 * on-device; only the header is touched after the data write succeeded. */
esp_err_t slideshow_store_slot(uint8_t slot, const uint8_t *planes, size_t len);

/* Mark a slot empty (erases its metadata; frame bytes are left behind). */
esp_err_t slideshow_clear_slot(uint8_t slot);

/* Carousel tick: show the next slot whose frame length matches the current
 * panel. Skips the whole tick when the display is busy (BLE transfer or a
 * refresh in flight). Advances the RTC-stored progress on success. */
bool slideshow_show_next(void);

/* The carousel can run: enabled in config, partition present, >= 1 slot. */
bool slideshow_active(void);

/* Last shown slot (0-based), survives deep sleep via RTC memory. */
uint8_t slideshow_current(void);

/* Rewind the carousel cursor so the next slideshow_show_next() starts from
 * slot 1 (used when the user applies the carousel settings). */
void slideshow_restart(void);

/* Record the slot currently on screen (0-based) so the next tick resumes
 * after it instead of repeating or skipping it. */
void slideshow_set_current(uint8_t slot);

/* Config-save plumbing: wifi_portal and ble_link call slideshow_config_
 * applied() after saving settings; the owner of the carousel timer (power
 * manager) registers a callback here and re-evaluates it in its own task. */
void slideshow_set_config_cb(void (*cb)(void));
void slideshow_config_applied(void);

/* Attach "slideshow": {enable, interval, ready, slots[8], current} to an
 * INFO reply so the host can mirror the device-side slot state. */
void slideshow_info_json(cJSON *root);

#ifdef __cplusplus
}
#endif
