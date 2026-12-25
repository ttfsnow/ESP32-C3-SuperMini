#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Battery duty-cycle manager.
 *
 * 08:00-23:00  BLE on, Wi-Fi off (automatic light sleep).
 * 23:00-03:00  deep sleep.
 * 03:00        wake, sync time, refresh weather + calendar, deep sleep again.
 * 08:00        wake, sync time, back to day mode.
 * RST / power-on opens a 5-minute AP + BLE setup window first.
 *
 * The function does not return: it either enters deep sleep or blocks in the
 * day-mode loop.
 */
void power_manager_start(void);

#ifdef __cplusplus
}
#endif
