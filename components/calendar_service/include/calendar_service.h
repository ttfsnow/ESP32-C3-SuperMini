#pragma once

#include <stdbool.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start the background task that keeps the on-device calendar up to date.
 * render_on_boot = true renders a page immediately (daily refresh / setup
 * window). show_no_wifi_hint = true shows the "CONNECT AP 192.168.4.1" page
 * when no station link is available (setup window); otherwise the cached
 * calendar is rendered (battery daily refresh). */
esp_err_t calendar_service_start_with_mode(bool render_on_boot,
                                           bool show_no_wifi_hint);

/* Legacy behaviour: render on boot and show the no-Wi-Fi hint. */
esp_err_t calendar_service_start(void);

/* Block until the pending refresh has been rendered (or the timeout expires). */
bool calendar_service_wait_done(uint32_t timeout_ms);

/* True once SNTP has delivered a time update in this boot. */
bool calendar_service_time_synced(void);

/* Request an immediate refresh + redraw (used by the HTTP/BLE APIs). */
void calendar_service_refresh(void);

/* Re-read the configuration (timezone, panel, city/key) and redraw if needed. */
void calendar_service_config_changed(void);

/* Add calendar/weather status to an existing JSON object. */
void calendar_service_info_json(cJSON *root);

#ifdef __cplusplus
}
#endif
