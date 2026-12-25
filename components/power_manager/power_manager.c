#include "power_manager.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "app_core.h"
#include "ble_link.h"
#include "calendar_service.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "slideshow.h"
#include "wifi_portal.h"

static const char *TAG = "power";

/* Day/night duty cycle (local time). */
#define HOUR_DAY_START     8
#define HOUR_DAY_END       23
#define HOUR_REFRESH       3
#define MANUAL_WINDOW_MS   (5ULL * 60ULL * 1000ULL)
#define MANUAL_EXTEND_MS   (60ULL * 1000ULL)
#define REFRESH_TIMEOUT_MS 150000
#define SNTP_TIMEOUT_MS    30000
#define SETTLE_MS          200
#define RTC_MAGIC          0x504F5731u /* "POW1" */

typedef enum {
    NEXT_NONE = 0,
    NEXT_REFRESH,
    NEXT_DAY,
} next_stage_t;

/* Survives deep sleep, so the next boot knows why the RTC timer fired. */
typedef struct {
    uint32_t magic;
    uint32_t last_epoch;
    uint32_t sleep_seconds;
    uint8_t next;
} power_rtc_t;

RTC_DATA_ATTR static power_rtc_t s_rtc;

static EventGroupHandle_t s_events;
static esp_timer_handle_t s_timer;
static esp_timer_handle_t s_ble_timer;
static esp_timer_handle_t s_slide_timer;
static uint32_t s_timer_bit;
static bool s_ble_started;
static bool s_cal_started;
static bool s_manual_window;
static bool s_slide_running;

#define BIT_WINDOW  BIT0
#define BIT_NIGHT   BIT1
#define BIT_BLE_WIN BIT2
#define BIT_SLIDE   BIT3

/* ------------------------------------------------------------------ */
/* Time helpers                                                        */
/* ------------------------------------------------------------------ */

static void apply_timezone(void)
{
    const app_config_t *cfg = app_config_get();
    char tz[16];
    snprintf(tz, sizeof(tz), "CST%+d", -(int)cfg->tz_hours);
    setenv("TZ", tz, 1);
    tzset();
}

static bool time_valid(void)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int year = lt.tm_year + 1900;
    return year >= 2024 && year < 2100;
}

static int local_hour(void)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    return lt.tm_hour;
}

static uint32_t seconds_until_hour(int hour)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int now_sec = lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
    int target = hour * 3600;
    int diff = target - now_sec;
    if (diff <= 0) {
        diff += 24 * 3600;
    }
    return (uint32_t)diff;
}

/* The C3 has no 32.768 kHz crystal, so the RTC timer drifts. Every wake
 * restores the last known time before SNTP corrects it. */
static void restore_time(void)
{
    if (s_rtc.magic == RTC_MAGIC && s_rtc.last_epoch > 1700000000u) {
        struct timeval tv;
        tv.tv_sec = (time_t)(s_rtc.last_epoch + s_rtc.sleep_seconds);
        tv.tv_usec = 0;
        settimeofday(&tv, NULL);
    }
}

static void timer_cb(void *arg)
{
    (void)arg;
    xEventGroupSetBits(s_events, s_timer_bit);
}

static void ble_timer_cb(void *arg)
{
    (void)arg;
    xEventGroupSetBits(s_events, BIT_BLE_WIN);
}

static void slide_timer_cb(void *arg)
{
    (void)arg;
    xEventGroupSetBits(s_events, BIT_SLIDE);
}

/* Start or stop the carousel timer with the day BLE window. The slideshow
 * deliberately follows the BLE window: the window is the board's notion of
 * "active hours", and a carousel frame is never worth waking the radio-less
 * night for. When the window opens, the first slide shows right away. */
static void slide_timer_update(bool window_open)
{
    bool want = window_open && s_slide_timer && slideshow_active();
    if (want == s_slide_running) {
        return;
    }
    s_slide_running = false;
    if (s_slide_timer) {
        esp_timer_stop(s_slide_timer);
    }
    if (!want) {
        return;
    }
    uint64_t us = (uint64_t)app_config_get()->slideshow_interval_min * 60ULL * 1000000ULL;
    if (esp_timer_start_periodic(s_slide_timer, us) == ESP_OK) {
        s_slide_running = true;
        ESP_LOGI(TAG, "carousel running: every %u min",
                 app_config_get()->slideshow_interval_min);
        /* Kick off the first slide now instead of waiting a full interval. */
        slideshow_show_next();
    }
}

/* Runs in the HTTP/NimBLE task after a config save: rewind the carousel so
 * an enable starts over from slot 1, then poke the power task to re-evaluate
 * the carousel timer in its own context (ble_window_update). */
static void on_slideshow_config(void)
{
    if (app_config_get()->slideshow_enable && slideshow_ready()) {
        slideshow_restart();
    }
    if (s_events) {
        xEventGroupSetBits(s_events, BIT_BLE_WIN);
    }
}

static void start_ble_timer(uint64_t ms)
{
    if (!s_ble_timer) {
        return;
    }
    esp_timer_stop(s_ble_timer);
    esp_timer_start_once(s_ble_timer, ms * 1000ULL);
}

static void start_timer(uint32_t bit, uint64_t ms)
{
    s_timer_bit = bit;
    esp_timer_stop(s_timer);
    esp_timer_start_once(s_timer, ms * 1000ULL);
}

static void deep_sleep(next_stage_t next, uint32_t seconds)
{
    if (seconds < 60) {
        seconds = 60; /* never spin in a wake/sleep loop */
    }
    if (app_config_get()->auto_sleep) {
        app_display_sleep();
    }
    s_rtc.magic = RTC_MAGIC;
    if (time_valid()) {
        s_rtc.last_epoch = (uint32_t)time(NULL);
    }
    s_rtc.sleep_seconds = seconds;
    s_rtc.next = (uint8_t)next;

    ESP_LOGI(TAG, "deep sleep %u s (next=%d)", seconds, next);
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    esp_deep_sleep_start();
}

/* ------------------------------------------------------------------ */
/* Service bring-up                                                    */
/* ------------------------------------------------------------------ */

static bool start_wifi(bool ap)
{
    esp_err_t err = wifi_portal_start_mode(ap, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi start failed: %s", esp_err_to_name(err));
        return false;
    }
    wifi_portal_set_calendar_hooks(calendar_service_refresh,
                                   calendar_service_config_changed,
                                   calendar_service_info_json);
    return true;
}

static void start_ble(void)
{
    if (s_ble_started) {
        return;
    }
    esp_err_t err = ble_link_init(app_device_name());
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ble init failed: %s", esp_err_to_name(err));
        return;
    }
    s_ble_started = true;
    app_display_set_status_cb(ble_link_post_status, NULL);
}

static void start_calendar(bool render_on_boot, bool show_no_wifi)
{
    if (s_cal_started) {
        if (render_on_boot) {
            calendar_service_refresh();
        }
        return;
    }
    if (calendar_service_start_with_mode(render_on_boot, show_no_wifi) == ESP_OK) {
        s_cal_started = true;
    } else {
        ESP_LOGW(TAG, "calendar start failed");
    }
}

static void wait_display_idle(uint32_t timeout_ms)
{
    uint32_t waited = 0;
    while (app_display_busy() && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        waited += SETTLE_MS;
    }
}

static void run_day_mode(void);

/* ------------------------------------------------------------------ */
/* Duty-cycle stages                                                   */
/* ------------------------------------------------------------------ */

/* 03:00: wake, sync time, refresh weather + calendar, go back to sleep. */
static void run_refresh_mode(void)
{
    restore_time();
    apply_timezone();

    if (app_display_user_content() || slideshow_active()) {
        /* The setup window ended shortly before 3:00 and the screen holds a
         * user-uploaded frame (or the carousel owns the screen): keep it and
         * sleep straight to the day window. */
        uint32_t secs = time_valid() ? seconds_until_hour(HOUR_DAY_START)
                                     : (HOUR_DAY_START - HOUR_REFRESH) * 3600u;
        ESP_LOGI(TAG, "user frame on screen, skipping the daily refresh");
        deep_sleep(NEXT_DAY, secs);
    }

    bool wifi_ok = false;
    if (app_config_sta_count() > 0) {
        wifi_ok = start_wifi(false);
    }
    start_calendar(true, false);

    if (calendar_service_wait_done(REFRESH_TIMEOUT_MS)) {
        ESP_LOGI(TAG, "daily refresh finished%s", wifi_ok ? "" : " (cached)");
    } else {
        ESP_LOGW(TAG, "daily refresh timed out");
    }
    if (wifi_ok) {
        wifi_portal_stop();
    }
    wait_display_idle(60000);

    uint32_t secs = time_valid() ? seconds_until_hour(HOUR_DAY_START)
                                 : (HOUR_DAY_START - HOUR_REFRESH) * 3600u;
    deep_sleep(NEXT_DAY, secs);
}

/* 08:00: wake, sync time, then run the day-time BLE mode until 23:00. */
static void run_wake_day(void)
{
    restore_time();
    apply_timezone();

    if (app_config_sta_count() > 0) {
        if (start_wifi(false)) {
            start_calendar(false, false);
            uint32_t waited = 0;
            while (!calendar_service_time_synced() && waited < SNTP_TIMEOUT_MS) {
                vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
                waited += SETTLE_MS;
            }
            if (calendar_service_time_synced()) {
                ESP_LOGI(TAG, "time synced");
            } else {
                ESP_LOGW(TAG, "SNTP timeout, using the RTC estimate");
            }
            wifi_portal_stop();
        }
    } else {
        start_calendar(false, false);
    }
    run_day_mode();
}

/* Bring the day-time BLE window up or down according to the app config.
 * Inside [ble_day_start, ble_day_end) the NimBLE stack runs and the chip
 * light-sleeps between radio events (CONFIG_BT_CTRL_MAIN_XTAL_PU_DURING_
 * LIGHT_SLEEP keeps the sleep-clock XTAL powered). Outside the window the
 * stack is fully torn down so plain automatic light sleep resumes. A window
 * with start >= end keeps BLE off for the whole day (the 5-minute RST setup
 * window still advertises). BLE is re-inited on the fly, so ble_link_deinit
 * must not release the BT controller RAM. */
static void ble_window_update(void)
{
    const app_config_t *cfg = app_config_get();
    int start = cfg->ble_day_start;
    int end = cfg->ble_day_end;

    if (!s_ble_timer) {
        /* No boundary timer (creation failed): fall back to BLE all day. */
        start_ble();
        return;
    }
    if (!time_valid()) {
        /* No SNTP yet: run_day_mode() keeps the device awake until reset, so
         * keep BLE available instead of tearing it down after the setup
         * window (otherwise the phone can never reconnect without a power
         * cycle). */
        if (!s_ble_started) {
            ESP_LOGI(TAG, "time not synced, keeping BLE available");
            start_ble();
        }
        return;
    }
    if (start > 23 || end > 23 || start >= end) {
        /* Day BLE disabled. */
        slide_timer_update(false);
        if (s_ble_started) {
            ESP_LOGI(TAG, "day BLE disabled in config, stopping BLE");
            ble_link_deinit();
            s_ble_started = false;
        }
        return;
    }

    int hour = local_hour();
    if (hour >= start && hour < end) {
        if (!s_ble_started) {
            ESP_LOGI(TAG, "day BLE window open (%02d:00-%02d:00)", start, end);
            start_ble();
        }
        slide_timer_update(true);
        start_ble_timer((uint64_t)seconds_until_hour(end) * 1000ULL);
    } else {
        slide_timer_update(false);
        if (s_ble_started) {
            if (app_display_busy() || ble_link_connected()) {
                /* Never cut a running transfer or refresh: re-check soon. */
                start_ble_timer(MANUAL_EXTEND_MS);
                return;
            }
            ESP_LOGI(TAG, "day BLE window closed (%02d:00-%02d:00)", start, end);
            ble_link_deinit();
            s_ble_started = false;
        }
        start_ble_timer((uint64_t)seconds_until_hour(start) * 1000ULL);
    }
}

/* 08:00-23:00: Wi-Fi is off, BLE is up inside its configured window, and the
 * chip lives in automatic light sleep until the night timer fires. */
static void run_day_mode(void)
{
    ble_window_update();
    start_calendar(false, false);

    if (!time_valid()) {
        /* No SNTP yet (usually the saved router is unreachable). Never
         * schedule a deep sleep based on a bogus 1970 clock. Keep BLE on so
         * the phone can still connect (ble_window_update() made sure the
         * stack is running) until a reset re-opens the setup window. */
        ESP_LOGW(TAG, "time not synced, staying awake until reset");
        for (;;) {
            EventBits_t bits = xEventGroupWaitBits(s_events, BIT_BLE_WIN | BIT_SLIDE,
                                                   pdTRUE, pdFALSE,
                                                   pdMS_TO_TICKS(1000));
            if (bits & BIT_SLIDE) {
                slideshow_show_next();
            }
            if (bits & BIT_BLE_WIN) {
                ble_window_update();
            }
        }
    }

    uint32_t secs = seconds_until_hour(HOUR_DAY_END);
    ESP_LOGI(TAG, "day mode (light sleep), night sleep in %u s", secs);
    start_timer(BIT_NIGHT, (uint64_t)secs * 1000ULL);

    for (;;) {
        EventBits_t bits = xEventGroupWaitBits(s_events,
                                               BIT_NIGHT | BIT_BLE_WIN | BIT_SLIDE,
                                               pdTRUE, pdFALSE, portMAX_DELAY);
        if (bits & BIT_NIGHT) {
            break;
        }
        if (bits & BIT_SLIDE) {
            /* Carousel tick. A frame refresh already in flight (or a BLE
             * transfer holding the staging buffer) simply skips this tick. */
            slideshow_show_next();
        }
        if (bits & BIT_BLE_WIN) {
            ble_window_update();
        }
    }

    /* Do not cut a running panel refresh short at 23:00. */
    slide_timer_update(false);
    wait_display_idle(3 * MANUAL_EXTEND_MS + 60000);

    if (app_display_user_content() || slideshow_active()) {
        /* User-uploaded frame or carousel on screen: skip the 3:00 calendar
         * refresh entirely and sleep straight to the next day window. Time is
         * still re-synced by SNTP on the 8:00 wake, so the RTC drift stays
         * bounded. */
        ESP_LOGI(TAG, "user frame on screen, night sleep skips 3:00");
        deep_sleep(NEXT_DAY, seconds_until_hour(HOUR_DAY_START));
    }

    deep_sleep(NEXT_REFRESH, seconds_until_hour(HOUR_REFRESH));
}

/* Cold boot / RST: open the 5-minute AP + BLE window for setup and uploads. */
static void run_manual_window(void)
{
    s_manual_window = true;
    /* Interactive setup window: keep the panel awake so clear/test/calendar/
     * image commands work repeatedly without relying on RST-to-wake. */
    app_display_set_hold(APP_DISPLAY_HOLD_MANUAL, true);
    ESP_LOGI(TAG, "setup window: AP + BLE for 5 minutes");

    bool wifi_ok = start_wifi(true);
    start_ble();
    /* NOTE: keep advertising at 1 s even in the window. 150 ms bursts drag
     * the 3.3 V rail while the panel charge pump is mid-refresh and wedge
     * the controller (BUSY timeout). 1 s is proven safe. */
    /* With the carousel enabled the screen belongs to the slots, so the boot
     * calendar render would be overwritten by the first slide anyway. */
    start_calendar(app_config_get()->calendar_boot != 0 && !slideshow_active(),
                   true);

    for (;;) {
        start_timer(BIT_WINDOW, MANUAL_WINDOW_MS);
        xEventGroupWaitBits(s_events, BIT_WINDOW, pdTRUE, pdFALSE, portMAX_DELAY);

        /* Do not cut a running image upload or an active BLE session short. */
        for (int i = 0; i < 3 && (app_display_busy() || ble_link_connected()); i++) {
            vTaskDelay(pdMS_TO_TICKS(MANUAL_EXTEND_MS));
        }
        if (app_config_sta_count() == 0) {
            ESP_LOGW(TAG, "no STA configured yet, keeping the setup window open");
            continue;
        }
        break;
    }

    s_manual_window = false;
    app_display_set_hold(APP_DISPLAY_HOLD_MANUAL, false);
    if (wifi_ok) {
        wifi_portal_stop();
    }

    if (!time_valid()) {
        ESP_LOGW(TAG, "time not synced, staying awake until reset");
        run_day_mode();
        return;
    }

    int hour = local_hour();
    if (hour >= HOUR_DAY_START && hour < HOUR_DAY_END) {
        run_day_mode();
    } else if (hour >= HOUR_DAY_END || hour < HOUR_REFRESH) {
        deep_sleep(NEXT_REFRESH, seconds_until_hour(HOUR_REFRESH));
    } else {
        deep_sleep(NEXT_DAY, seconds_until_hour(HOUR_DAY_START));
    }
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

void power_manager_start(void)
{
    s_events = xEventGroupCreate();
    if (!s_events) {
        ESP_LOGE(TAG, "event group alloc failed");
        return;
    }

    esp_timer_create_args_t timer_args = {
        .callback = timer_cb,
        .arg = NULL,
        .name = "power_timer",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&timer_args, &s_timer) != ESP_OK) {
        ESP_LOGE(TAG, "power timer create failed");
        return;
    }

    esp_timer_create_args_t ble_timer_args = {
        .callback = ble_timer_cb,
        .arg = NULL,
        .name = "ble_window_timer",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&ble_timer_args, &s_ble_timer) != ESP_OK) {
        ESP_LOGW(TAG, "ble window timer create failed, day BLE always on");
        s_ble_timer = NULL;
    }

    esp_timer_create_args_t slide_timer_args = {
        .callback = slide_timer_cb,
        .arg = NULL,
        .name = "slide_timer",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&slide_timer_args, &s_slide_timer) != ESP_OK) {
        ESP_LOGW(TAG, "slide timer create failed, carousel disabled");
        s_slide_timer = NULL;
    }

    /* Slot metadata lives in the slideshow flash partition. */
    slideshow_init();
    slideshow_set_config_cb(on_slideshow_config);

    esp_pm_config_t pm = {
        .max_freq_mhz = 80,
        .min_freq_mhz = 80,
        .light_sleep_enable = true,
    };
    esp_err_t err = esp_pm_configure(&pm);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure: %s", esp_err_to_name(err));
    }

    apply_timezone();

    bool from_sleep = (esp_reset_reason() == ESP_RST_DEEPSLEEP) &&
                      (s_rtc.magic == RTC_MAGIC);
    if (from_sleep) {
        next_stage_t next = (next_stage_t)s_rtc.next;
        s_rtc.magic = 0;
        ESP_LOGI(TAG, "woke from deep sleep, next=%d, reason=%d",
                 next, (int)esp_reset_reason());
        if (next == NEXT_REFRESH) {
            run_refresh_mode();
        } else {
            run_wake_day();
        }
    } else {
        ESP_LOGI(TAG, "cold boot / reset, opening setup window");
        /* RST / power-on ends the user-frame hold: the 3:00 daily calendar
         * refresh resumes (and with calendar_boot on, the window re-renders
         * the calendar right away). */
        app_display_reset_user_content();
        run_manual_window();
    }
}
