#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "epd.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_VERSION "2.4.0"
#define APP_CONFIG_MAGIC 0x45504432u /* "EPD2" */
#define APP_CONFIG_VERSION 7
#define APP_CONFIG_VERSION_V6 6
#define APP_CONFIG_VERSION_V5 5
#define APP_CONFIG_VERSION_V4 4
#define APP_CONFIG_VERSION_V3 3
#define APP_CONFIG_VERSION_V2 2
#define APP_CONFIG_VERSION_LEGACY 1
#define APP_COLOR_INVERT_AUTO 0xFF

/* Number of home-WiFi credentials kept (1 primary + N-1 fallbacks). */
#define APP_STA_MAX 3

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t panel_id;
    uint8_t color_invert; /* 0 = direct, 1 = invert, 0xFF = panel default */
    uint8_t auto_sleep;
    char ap_ssid[33];
    char ap_password[65];
    char sta_ssid[33];
    char sta_password[65];
    /* --- v2: on-device calendar / weather --- */
    uint8_t calendar_boot;  /* render the calendar once after boot */
    uint8_t week_start;     /* 0 Sunday, 1 Monday */
    uint8_t cal_rotate;     /* 0..3 = 0/90/180/270 */
    int8_t tz_hours;        /* UTC offset, default +8 */
    char weather_key[33];   /* QWeather API key */
    char weather_city[33];  /* city name or LocationID */
    /* --- v3: custom QWeather API host (new accounts use a dedicated host) --- */
    char weather_host[65];  /* e.g. devapi.qweather.com or xxx.re.qweatherapi.com */
    /* --- v4: J-Calendar compatible 4.2" page --- */
    uint8_t si_type;        /* 0 = month calendar, 1 = class schedule */
    uint8_t weather_type;   /* 0 = daily forecast, 1 = current weather */
    char countdown_label[16]; /* 倒计日名称, e.g. "生日" */
    char countdown_date[9];   /* 倒计日日期 yyyymmdd */
    char study_schedule[800]; /* 课程表: "430;一,语文,...;二,...;" */
    /* --- v5: fallback STA networks (slot 0 = sta_ssid / sta_password) --- */
    char sta_extra_ssid[APP_STA_MAX - 1][33];
    char sta_extra_password[APP_STA_MAX - 1][65];
    /* --- v6: day-time BLE window (local hours 0-23, default 8:00-23:00) --- */
    uint8_t ble_day_start;  /* hour BLE comes up; >= ble_day_end = BLE off all day */
    uint8_t ble_day_end;    /* hour BLE goes down */
    /* --- v7: flash-stored slideshow (carousel inside the day BLE window) --- */
    uint8_t slideshow_enable;        /* 1 = carousel runs while the BLE window is open */
    uint16_t slideshow_interval_min; /* minutes between slides, 30..1440 */
} app_config_t;

/* STA credentials are kept in APP_STA_MAX slots: slot 0 is the primary network
 * (sta_ssid / sta_password), the rest are fallbacks tried in order. */
const char *app_config_sta_ssid(uint8_t slot);
const char *app_config_sta_password(uint8_t slot);
uint8_t app_config_sta_count(void);

esp_err_t app_config_init(void);
const app_config_t *app_config_get(void);
esp_err_t app_config_save(void);

/*
 * Apply settings from JSON. Recognised keys:
 *   panel_id, color_invert, auto_sleep, ap_ssid, ap_password,
 *   sta_ssid, sta_password, sta_list (array of {ssid, password}),
 *   calendar_boot, week_start, cal_rotate, tz_hours,
 *   ble_day_start, ble_day_end (day BLE window hours 0-23, start >= end = off),
 *   slideshow_enable, slideshow_interval_min (flash carousel, 30..1440 min),
 *   weather_key, weather_city, weather_host,
 *   si_type, weather_type, countdown_label, countdown_date, study_schedule
 * Legacy keys s/ss/p are accepted as well.
 * `reboot_required` is set when panel_id changes.
 */
esp_err_t app_config_apply_json(const cJSON *root, bool *reboot_required);
cJSON *app_config_to_json(void);

const char *app_device_id(void);
const char *app_device_name(void);
bool app_color_invert_effective(void);

/* ------------------------------------------------------------------------- */
/* Display manager                                                            */
/* ------------------------------------------------------------------------- */

esp_err_t app_display_init(void);

/* Acquire the single shared staging buffer. expected_len is 1 or 2 planes. */
bool app_display_begin(size_t expected_len);
uint8_t *app_display_buffer(size_t *capacity);
bool app_display_write(size_t offset, const uint8_t *data, size_t len);
bool app_display_set_received(size_t bytes);
bool app_display_submit(void);
void app_display_abort(void);

bool app_display_clear(void);
bool app_display_test_pattern(void);
bool app_display_sleep(void);
bool app_display_busy(void);

/* Screen-content ownership for the battery duty cycle. Marks whether the
 * frame on screen was pushed by the user (image upload / clear / test
 * pattern) or rendered by the calendar service. The marker lives in RTC
 * no-init memory: it survives deep sleep (and any reset while the board
 * stays powered), so the nightly 3:00 calendar refresh can be skipped as
 * long as the user's frame is on screen. It is reset explicitly on cold
 * boot / RST, and lost on a power cycle. */
void app_display_set_user_content(bool user);
void app_display_reset_user_content(void);
bool app_display_user_content(void);

/* Keep the panel awake while an interactive session is active (setup window
 * or a live BLE connection). Releasing the last hold puts the panel back to
 * deep sleep when auto_sleep is enabled. */
typedef enum {
    APP_DISPLAY_HOLD_MANUAL = 1u << 0, /* 5-minute RST/AP setup window */
    APP_DISPLAY_HOLD_BLE    = 1u << 1, /* a BLE client is connected */
} app_display_hold_source_t;
void app_display_set_hold(uint8_t source, bool hold);
bool app_display_panel_held(void);

size_t app_display_plane_bytes(void);
uint16_t app_display_width(void);
uint16_t app_display_height(void);
uint8_t app_display_colors(void);
const epd_panel_info_t *app_display_panel(void);
cJSON *app_display_info_json(void);

typedef void (*app_status_cb_t)(const char *json, void *arg);
void app_display_set_status_cb(app_status_cb_t cb, void *arg);

#ifdef __cplusplus
}
#endif
