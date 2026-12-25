#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Weather snapshot used by the on-device calendar renderer. */
typedef struct {
    bool valid;
    int8_t temp;
    int8_t feels_like;
    uint8_t humidity;
    int8_t wind_scale;
    uint16_t icon;              /* QWeather icon code */
    uint8_t forecast_count;     /* 0..3 */
    int8_t high[3];
    int8_t low[3];
    uint16_t icons[3];
    uint8_t fmonth[3];
    uint8_t fday[3];
    uint32_t updated;           /* unix time of the observation */
    /* --- text fields: the reference 4.2" page shows the condition and the
     * wind direction next to the icon, so the strings are cached as well. */
    char text[24];              /* now.text, e.g. "晴" / "多云" */
    char wind_dir[12];          /* now.windDir, e.g. "东南风" */
    char text_day[3][24];       /* 3d.textDay */
    char wind_dir_day[3][12];   /* 3d.windDirDay */
    uint8_t humidity_day[3];    /* 3d.humidity */
    uint8_t wind_scale_day[3];  /* 3d.windScaleDay */
} cal_weather_t;

/* Page options for the J-Calendar compatible 4.2" layout. */
typedef struct {
    const char *schedule;       /* class table config string, may be NULL */
    const char *countdown_label;/* countdown day name, may be NULL */
    const char *countdown_date; /* yyyymmdd, may be NULL */
    uint8_t mode;               /* 0 = month calendar, 1 = class schedule */
    uint8_t weather_type;       /* 0 = daily forecast, 1 = current weather */
} cal_page_opts_t;

/*
 * Render one full calendar page into the e-paper planes.
 *   black: bit=1 white, bit=0 black
 *   color: bit=1 red (already converted for epd_display with color_invert=false)
 * `rotation` is 0/90/180/270 (0..3). `timestamp` is local epoch seconds.
 * When color is NULL the page is rendered monochrome.
 */
void calendar_render(uint8_t *black, uint8_t *color,
                     uint16_t panel_w, uint16_t panel_h,
                     uint8_t rotation, int32_t timestamp,
                     uint8_t week_start, const cal_weather_t *weather);

/* Same as calendar_render() but also accepts the class-schedule/countdown
 * options of the 4.2" reference layout. */
void calendar_render_ex(uint8_t *black, uint8_t *color,
                        uint16_t panel_w, uint16_t panel_h,
                        uint8_t rotation, int32_t timestamp,
                        uint8_t week_start, const cal_weather_t *weather,
                        const cal_page_opts_t *opts);

/* Render an ASCII status page (e.g. no Wi-Fi / no time) into the planes. */
void calendar_render_message(uint8_t *black, uint8_t *color,
                             uint16_t panel_w, uint16_t panel_h,
                             uint8_t rotation,
                             const char *line1, const char *line2, const char *line3);

#ifdef __cplusplus
}
#endif
