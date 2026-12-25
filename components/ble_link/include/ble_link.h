#pragma once

#include <stdbool.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ble_link_init(const char *device_name);

/* Fully stop the NimBLE host and the BT controller so the chip can enter
 * automatic light sleep in battery day mode. BLE comes back only on the next
 * boot (setup window). */
void ble_link_deinit(void);

/* Switch the advertising interval: fast (150 ms) for the interactive setup
 * window so phones connect reliably, slow (1 s) for battery day mode. */
void ble_link_set_fast_adv(bool fast);


/* Thread-safe status notification; JSON is copied and queued to the NimBLE task. */
void ble_link_post_status(const char *json, void *arg);

bool ble_link_connected(void);
void ble_link_info_json(cJSON *root);

#ifdef __cplusplus
}
#endif
