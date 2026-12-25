#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start Wi-Fi. ap_enable opens the config AP + HTTP server, sta_enable joins
 * the saved home network. The battery firmware uses STA-only for the daily
 * refresh and AP+STA only for the 5-minute setup window. */
esp_err_t wifi_portal_start_mode(bool ap_enable, bool sta_enable);

/* Convenience wrapper: AP + STA (legacy behaviour). */
esp_err_t wifi_portal_start(void);

/* Stop the HTTP server and the Wi-Fi driver, used before deep sleep. */
void wifi_portal_stop(void);

/* True after wifi_portal_start_mode() and before wifi_portal_stop(). */
bool wifi_portal_started(void);

/* Re-apply AP/STA credentials from the current app config. */
esp_err_t wifi_portal_apply_config(void);

/* Add Wi-Fi details to an existing JSON object (used by HTTP and BLE). */
void wifi_portal_info_json(cJSON *root);

const char *wifi_portal_ip(void);
bool wifi_portal_sta_connected(void);

/* Last STA disconnect reason code (0 = connected or never tried). */
uint8_t wifi_portal_sta_reason(void);

/* Optional calendar hooks, registered from main to avoid a circular
 * dependency between the portal and the calendar service. */
typedef void (*wifi_portal_action_cb_t)(void);
typedef void (*wifi_portal_info_cb_t)(cJSON *root);
void wifi_portal_set_calendar_hooks(wifi_portal_action_cb_t refresh,
                                    wifi_portal_action_cb_t config_changed,
                                    wifi_portal_info_cb_t info);

#ifdef __cplusplus
}
#endif
