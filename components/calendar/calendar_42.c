/*
 * J-Calendar compatible 4.2" page (400x300).
 *
 * This renderer is a port of the reference firmware (jcalendar-main,
 * src/screen_ink.cpp) for the 4.2" three colour panel: same fonts, same
 * coordinates, same colours, same class-timetable page. The layout numbers
 * below are the reference ones, so do not "tidy them up" without comparing
 * against screen_ink.cpp first.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Adafruit_GFX.h"
#include "Lunar.h"
#include "calendar.h"
#include "fonts.h"

/* Fonts, identical to the reference firmware. */
#define F_BIG u8g2_font_fub25_tn           /* year/month/day header  */
#define F_NUM u8g2_font_fub17_tn           /* calendar date numbers  */
#define F_NUM_SM u8g2_font_fub14_tn        /* countdown digits       */
#define F_TEXT u8g2_font_wqy16_t_gb2312    /* main Chinese text      */
#define F_SUB u8g2_font_wqy12_t_gb2312     /* secondary Chinese text */
#define F_TEMP u8g2_font_tenthinnerguys_tf /* temperature digits     */
#define F_ICON u8g2_font_qweather_icon_16  /* QWeather icon set      */

#define REF_W 400
#define REF_H 300

/* Layout of the reference firmware (calLayout). */
#define TOP_Y 0
#define TOP_H 60
#define HEADER_H 20
#define DAY_W 56
#define WEATHER_X 300

#define GRID_X ((REF_W - 7 * DAY_W) / 2) /* 4 px side margin of the grid */

typedef struct {
    int16_t yearX;
    int16_t yearY;
    int16_t weekX;
    int16_t weekY;
    int16_t lunarYearX;
    int16_t lunarYearY;
    int16_t lunarDayX;
    int16_t lunarDayY;
    int16_t cdDayX;
    int16_t cdDayY;
    int16_t headerY;
    int16_t daysY;
} ref_layout_t;

/* Filled while the month grid is drawn, then reused by the header block: the
 * reference firmware draws the header last because it needs today's colour. */
static uint16_t s_today_color = GFX_BLACK;
static char s_today_lunar_year[32];
static char s_today_lunar_day[32];

/* Local date of the page being rendered (needed by the countdown). */
static int s_ref_year;
static int s_ref_mon;
static int s_ref_day;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int16_t str_w(Adafruit_GFX *g, const uint8_t *font, const char *s)
{
    GFX_setFont(g, font);
    return GFX_getUTF8Width(g, s);
}

/* Baseline anchored text, opaque so the glyph box is cleared with `bg`. */
static void draw_str(Adafruit_GFX *g, const uint8_t *font, int16_t x, int16_t y,
                     const char *s, uint16_t fg, uint16_t bg)
{
    GFX_setFont(g, font);
    GFX_setFontMode(g, 0);
    GFX_setTextColor(g, fg, bg);
    GFX_drawUTF8(g, x, y, s);
}

/* Centered text inside [x, x + w). */
static void draw_str_mid(Adafruit_GFX *g, const uint8_t *font, int16_t x, int16_t w,
                         int16_t y, const char *s, uint16_t fg, uint16_t bg)
{
    draw_str(g, font, x + (w - str_w(g, font, s)) / 2, y, s, fg, bg);
}

static void utf8_encode(uint16_t cp, char *out)
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        out[1] = '\0';
    } else if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        out[2] = '\0';
    } else {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        out[3] = '\0';
    }
}

/* Days since 1970-01-01 (Howard Hinnant's civil calendar algorithms). */
static int32_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    const int32_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = (uint32_t)(y - era * 400);
    const uint32_t doy = (uint32_t)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    const uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int32_t)doe - 719468;
}

static void civil_from_days(int32_t z, int *y, int *m, int *d)
{
    z += 719468;
    const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint32_t doe = (uint32_t)(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int32_t yy = (int32_t)yoe + era * 400;
    const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint32_t mp = (5 * doy + 2) / 153;
    const uint32_t dd = doy - (153 * mp + 2) / 5 + 1;
    const uint32_t mm = mp + (mp < 10 ? 3 : -9);
    *y = (int)(yy + (mm <= 2));
    *m = (int)mm;
    *d = (int)dd;
}

/* ISO 8601 week number, the same value strftime("%V") produces. */
static int iso_week_number(int year, int month, int day)
{
    int32_t jdn = days_from_civil(year, month, day);
    int wd = (int)((jdn + 4) % 7); /* 0 = Sunday */
    if (wd < 0) {
        wd += 7;
    }
    const int iso_wd = (wd == 0) ? 7 : wd;
    const int32_t thursday = jdn + (4 - iso_wd);
    int ty, tm, td;
    civil_from_days(thursday, &ty, &tm, &td);
    return (int)((thursday - days_from_civil(ty, 1, 1)) / 7) + 1;
}

static uint8_t month_days(int year, int month)
{
    static const uint8_t d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 31;
    }
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) {
        return 29;
    }
    return d[month - 1];
}

/* ------------------------------------------------------------------ */
/* Weather icon mapping (QWeather code -> private use codepoint)        */
/* ------------------------------------------------------------------ */

static const char *weather_glyph(uint16_t id)
{
    static char buf[5];
    uint16_t cp;
    if (id >= 100 && id <= 104) {
        cp = (uint16_t)(0xF101 + (id - 100));
    } else if (id >= 150 && id <= 153) {
        cp = (uint16_t)(0xF106 + (id - 150));
    } else if (id >= 300 && id <= 318) {
        cp = (uint16_t)(0xF10A + (id - 300));
    } else if (id >= 350 && id <= 351) {
        cp = (uint16_t)(0xF11D + (id - 350));
    } else if (id == 399) {
        cp = 0xF11F;
    } else if (id >= 400 && id <= 410) {
        cp = (uint16_t)(0xF120 + (id - 400));
    } else if (id == 456) {
        cp = 0xF12B;
    } else if (id == 457) {
        cp = 0xF12C;
    } else if (id == 499) {
        cp = 0xF12D;
    } else if (id >= 500 && id <= 504) {
        cp = (uint16_t)(0xF12E + (id - 500));
    } else if (id >= 507 && id <= 515) {
        cp = (uint16_t)(0xF133 + (id - 507));
    } else if (id >= 800 && id <= 807) {
        cp = (uint16_t)(0xF13C + (id - 800));
    } else if (id == 900) {
        cp = 0xF144;
    } else if (id == 901) {
        cp = 0xF145;
    } else {
        cp = 0xF146; /* unknown */
    }
    utf8_encode(cp, buf);
    return buf;
}

/* ------------------------------------------------------------------ */
/* Top block: year/month/day, ISO week, lunar date, countdown, weather  */
/* ------------------------------------------------------------------ */

static void draw_year_block(Adafruit_GFX *g, const ref_layout_t *L, const tm_t *tm)
{
    char buf[20];
    int16_t x = L->yearX;
    const int16_t y = L->yearY;

    snprintf(buf, sizeof(buf), "%d", (int)(tm->tm_year + YEAR0));
    draw_str(g, F_BIG, x, y, buf, s_today_color, GFX_WHITE);
    x += str_w(g, F_BIG, buf);
    draw_str(g, F_TEXT, x, y, "年", GFX_BLACK, GFX_WHITE);
    x += str_w(g, F_TEXT, "年");

    snprintf(buf, sizeof(buf), "%d", (int)(tm->tm_mon + 1));
    draw_str(g, F_BIG, x, y, buf, s_today_color, GFX_WHITE);
    x += str_w(g, F_BIG, buf);
    draw_str(g, F_TEXT, x, y, "月", GFX_BLACK, GFX_WHITE);
    x += str_w(g, F_TEXT, "月");

    snprintf(buf, sizeof(buf), "%d", (int)tm->tm_mday);
    draw_str(g, F_BIG, x, y, buf, s_today_color, GFX_WHITE);
    x += str_w(g, F_BIG, buf);
    draw_str(g, F_TEXT, x, y, "日", GFX_BLACK, GFX_WHITE);

    /* "第45周" under the date, the countdown continues behind it. */
    snprintf(buf, sizeof(buf), "第%d周",
             iso_week_number(tm->tm_year + YEAR0, tm->tm_mon + 1, tm->tm_mday));
    draw_str(g, F_TEXT, L->weekX, L->weekY, buf, s_today_color, GFX_WHITE);

    /* Today's lunar year / lunar date, 10 px right of the date string. */
    if (s_today_lunar_year[0]) {
        draw_str(g, F_SUB, L->lunarYearX, L->lunarYearY, s_today_lunar_year, GFX_BLACK,
                 GFX_WHITE);
    }
    if (s_today_lunar_day[0]) {
        draw_str(g, F_SUB, L->lunarDayX, L->lunarDayY, s_today_lunar_day, GFX_BLACK,
                 GFX_WHITE);
    } else {
        snprintf(buf, sizeof(buf), "星期%s", Lunar_DayString[tm->tm_wday % 7]);
        draw_str(g, F_TEXT, L->lunarDayX, L->lunarDayY, buf, GFX_BLACK, GFX_WHITE);
    }
}

static void draw_countdown(Adafruit_GFX *g, const ref_layout_t *L,
                           const char *label, const char *date)
{
    if (!label || !label[0] || !date || strlen(date) != 8) {
        return;
    }
    const int ty = atoi(date) / 10000;
    const int tmo = atoi(date) % 10000 / 100;
    const int td = atoi(date) % 100;
    if (ty < 1970 || tmo < 1 || tmo > 12 || td < 1 || td > 31) {
        return;
    }

    /* Compared in local date space, so the countdown flips at midnight. */
    const int32_t diff = days_from_civil(ty, tmo, td) -
                         days_from_civil(s_ref_year, s_ref_mon, s_ref_day);
    if (diff < 0) {
        return;
    }

    char days[12] = {0};
    const char *prefix;
    const char *middle = " 还有 ";
    const char *suffix;
    int16_t w_days = 0;
    if (diff == 0) {
        prefix = "今日 ";
        middle = NULL;
        suffix = " ！！！";
    } else {
        prefix = "距 ";
        snprintf(days, sizeof(days), "%d", (int)diff);
        suffix = " 天";
        w_days = str_w(g, F_NUM_SM, days);
    }

    const int16_t w_pre = str_w(g, F_SUB, prefix);
    const int16_t w_label = str_w(g, F_TEXT, label);
    const int16_t w_mid = middle ? str_w(g, F_SUB, middle) : 0;
    const int16_t w_suf = str_w(g, F_SUB, suffix);
    const int16_t begin_x = L->cdDayX;
    const int16_t margin =
        (WEATHER_X - begin_x - w_pre - w_label - w_mid - w_days - w_suf) / 2;
    int16_t x = (margin > 0 ? margin : 0) + begin_x;

    draw_str(g, F_SUB, x, L->cdDayY, prefix, GFX_BLACK, GFX_WHITE);
    x += w_pre;
    draw_str(g, F_TEXT, x, L->cdDayY, label, GFX_RED, GFX_WHITE);
    x += w_label;
    if (middle) {
        draw_str(g, F_SUB, x, L->cdDayY, middle, GFX_BLACK, GFX_WHITE);
        x += w_mid;
        draw_str(g, F_NUM_SM, x, L->cdDayY, days, GFX_RED, GFX_WHITE);
        x += w_days;
    }
    draw_str(g, F_SUB, x, L->cdDayY, suffix, GFX_BLACK, GFX_WHITE);
}

static void draw_weather(Adafruit_GFX *g, const cal_weather_t *wx, uint8_t weather_type)
{
    if (!wx || !wx->valid) {
        return;
    }
    char buf[32];
    const int16_t icon_y = TOP_Y + 44;
    const int16_t text_x = WEATHER_X + 28;
    const int16_t wind_y = TOP_Y + TOP_H - 6;
    int16_t x;

    if (weather_type == 1) {
        /* live weather: 晴 / 12°C | 45% / 东南风 3 级 */
        draw_str(g, F_ICON, WEATHER_X, icon_y, weather_glyph(wx->icon), GFX_BLACK, GFX_WHITE);
        draw_str(g, F_SUB, text_x, TOP_Y + 22, wx->text, GFX_BLACK, GFX_WHITE);
        snprintf(buf, sizeof(buf), "%d°C | %d%%", (int)wx->temp, (int)wx->humidity);
        draw_str(g, F_TEMP, text_x, TOP_Y + 37, buf, GFX_BLACK, GFX_WHITE);

        x = text_x;
        draw_str(g, F_SUB, x, wind_y, wx->wind_dir, GFX_BLACK, GFX_WHITE);
        x += str_w(g, F_SUB, wx->wind_dir) + 5;
        snprintf(buf, sizeof(buf), "%d", (int)wx->wind_scale);
        draw_str(g, F_TEMP, x, wind_y, buf, GFX_BLACK, GFX_WHITE);
        x += str_w(g, F_TEMP, buf) + 5;
        draw_str(g, F_SUB, x, wind_y, "级", GFX_BLACK, GFX_WHITE);
    } else {
        /* daily forecast: 多云 45% / 12 - 21°C / 东南风 3 级 */
        const uint16_t icon = wx->icons[0] ? wx->icons[0] : wx->icon;
        draw_str(g, F_ICON, WEATHER_X, icon_y, weather_glyph(icon), GFX_BLACK, GFX_WHITE);

        const char *text =
            (wx->forecast_count > 0 && wx->text_day[0][0]) ? wx->text_day[0] : wx->text;
        draw_str(g, F_SUB, text_x, TOP_Y + 22, text, GFX_BLACK, GFX_WHITE);

        x = text_x + str_w(g, F_SUB, text) + 5;
        snprintf(buf, sizeof(buf), "%d%%",
                 (int)(wx->forecast_count > 0 ? wx->humidity_day[0] : wx->humidity));
        draw_str(g, F_TEMP, x, TOP_Y + 22, buf, GFX_BLACK, GFX_WHITE);

        const int lo = wx->forecast_count > 0 ? wx->low[0] : wx->temp;
        const int hi = wx->forecast_count > 0 ? wx->high[0] : wx->temp;
        snprintf(buf, sizeof(buf), "%d - %d°C", lo, hi);
        draw_str(g, F_TEMP, text_x, TOP_Y + 37, buf, GFX_BLACK, GFX_WHITE);

        const char *wind = (wx->forecast_count > 0 && wx->wind_dir_day[0][0])
                               ? wx->wind_dir_day[0]
                               : wx->wind_dir;
        x = text_x;
        draw_str(g, F_SUB, x, wind_y, wind, GFX_BLACK, GFX_WHITE);
        snprintf(buf, sizeof(buf), " %d ",
                 (int)(wx->forecast_count > 0 ? wx->wind_scale_day[0] : wx->wind_scale));
        x += str_w(g, F_SUB, wind);
        draw_str(g, F_TEMP, x, wind_y, buf, GFX_BLACK, GFX_WHITE);
        x += str_w(g, F_TEMP, buf);
        draw_str(g, F_SUB, x, wind_y, "级", GFX_BLACK, GFX_WHITE);
    }
}

/* ------------------------------------------------------------------ */
/* Month calendar                                                      */
/* ------------------------------------------------------------------ */

/* Solar festivals of the reference firmware (day level only). */
typedef struct {
    uint8_t month;
    uint8_t day;
    const char *name;
} ref_festival_t;

static const ref_festival_t REF_FESTIVALS[] = {
    {1, 1, "元旦"},    {2, 14, "情人节"}, {3, 8, "妇女节"},  {3, 12, "植树节"},
    {4, 1, "愚人节"},  {5, 1, "劳动节"},  {5, 4, "青年节"},  {6, 1, "儿童节"},
    {7, 1, "建党节"},  {8, 1, "建军节"},  {9, 10, "教师节"}, {10, 1, "国庆节"},
    {11, 1, "万圣节"}, {12, 24, "平安夜"}, {12, 25, "圣诞节"},
};

static const struct {
    uint8_t month;
    uint8_t day;
    const char *name;
} LUNAR_FESTIVALS[] = {
    {1, 1, "春节"}, {1, 15, "元宵节"}, {5, 5, "端午节"},
    {7, 7, "七夕节"}, {8, 15, "中秋节"}, {9, 9, "重阳节"},
};

/* Cell label priority of the reference implementation:
 * solar term > solar festival > lunar month/day + lunar festivals. */
static void cell_label(int year, int month, int day, const struct Lunar_Date *lunar,
                       char *out, size_t cap)
{
    uint8_t jq_day = 0;
    if (GetJieQi((uint16_t)year, (uint8_t)month, (uint8_t)day, &jq_day) && jq_day == day) {
        const uint8_t jq = (uint8_t)((month - 1) * 2 + (day >= 15 ? 1 : 0));
        snprintf(out, cap, "%s", JieQiStr[jq]);
        return;
    }
    for (size_t i = 0; i < sizeof(REF_FESTIVALS) / sizeof(REF_FESTIVALS[0]); i++) {
        if (month == REF_FESTIVALS[i].month && day == REF_FESTIVALS[i].day) {
            snprintf(out, cap, "%s", REF_FESTIVALS[i].name);
            return;
        }
    }
    if (lunar->Date == 1) {
        snprintf(out, cap, "%s%s", lunar->IsLeap ? "闰" : "", Lunar_MonthString[lunar->Month]);
        return;
    }
    if (!lunar->IsLeap) {
        for (size_t i = 0; i < sizeof(LUNAR_FESTIVALS) / sizeof(LUNAR_FESTIVALS[0]); i++) {
            if (lunar->Month == LUNAR_FESTIVALS[i].month &&
                lunar->Date == LUNAR_FESTIVALS[i].day) {
                snprintf(out, cap, "%s", LUNAR_FESTIVALS[i].name);
                return;
            }
        }
    }
    snprintf(out, cap, "%s", Lunar_DateString[lunar->Date]);
}

static void draw_week_header(Adafruit_GFX *g, const ref_layout_t *L, uint8_t week_start)
{
    for (int i = 0; i < 7; i++) {
        const uint8_t wd = (uint8_t)((i + week_start) % 7);
        const uint16_t color = (wd == 0 || wd == 6) ? GFX_RED : GFX_BLACK;

        if (i == 0) {
            GFX_fillRect(g, 0, L->headerY, GRID_X, HEADER_H, color);
        } else if (i == 6) {
            GFX_fillRect(g, GRID_X + 7 * DAY_W, L->headerY, REF_W - (GRID_X + 7 * DAY_W),
                         HEADER_H, color);
        }
        GFX_fillRect(g, GRID_X + i * DAY_W, L->headerY, DAY_W, HEADER_H, color);

        draw_str_mid(g, F_TEXT, GRID_X + i * DAY_W, DAY_W, L->headerY + HEADER_H - 3,
                     Lunar_DayString[wd], GFX_WHITE, color);
    }
}

static void draw_month_grid(Adafruit_GFX *g, const ref_layout_t *L, const tm_t *tm,
                            uint8_t week_start)
{
    const int year = tm->tm_year + YEAR0;
    const int month = tm->tm_mon + 1;
    const int days = month_days(year, month);
    const int first_wd = day_of_week_get((uint8_t)month, 1, (unsigned short)year);
    const int shift_day = (first_wd - (int)week_start) >= 0 ? 0 : 7;
    const int rows = (first_wd + days - 1 - (int)week_start + shift_day) / 7 + 1;
    const int16_t cell_h = (int16_t)((REF_H - L->daysY) / (rows > 0 ? rows : 5));

    char buf[20];
    char label[24];

    for (int i = 0; i < days; i++) {
        const int num = first_wd + i - (int)week_start + shift_day;
        const int16_t x = (int16_t)(GRID_X + (num % 7) * DAY_W);
        const int16_t y = (int16_t)(L->daysY + (num / 7) * cell_h);
        const uint8_t wd = (uint8_t)((first_wd + i) % 7);
        const uint16_t color = (wd == 0 || wd == 6) ? GFX_RED : GFX_BLACK;
        const int day_num = i + 1;

        snprintf(buf, sizeof(buf), "%d", day_num);
        draw_str_mid(g, F_NUM, x, DAY_W, (int16_t)(y + cell_h / 2), buf, color, GFX_WHITE);

        struct Lunar_Date lunar;
        LUNAR_SolarToLunar(&lunar, (uint16_t)year, (uint8_t)month, (uint8_t)day_num);
        cell_label(year, month, day_num, &lunar, label, sizeof(label));
        if (label[0]) {
            draw_str_mid(g, F_TEXT, x, DAY_W, (int16_t)(y + cell_h - 4), label, color,
                         GFX_WHITE);
        }

        if (day_num == tm->tm_mday) {
            s_today_color = color;
            /* Today is marked with a double rounded red frame. */
            GFX_drawRoundRect(g, x, y + 1, DAY_W, cell_h, 4, GFX_RED);
            GFX_drawRoundRect(g, x + 1, y + 2, DAY_W - 2, cell_h - 2, 3, GFX_RED);

            snprintf(s_today_lunar_year, sizeof(s_today_lunar_year), "%s%s年 %s",
                     Lunar_StemStrig[LUNAR_GetStem(&lunar)],
                     Lunar_BranchStrig[LUNAR_GetBranch(&lunar)],
                     Lunar_ZodiacString[LUNAR_GetZodiac(&lunar)]);
            snprintf(s_today_lunar_day, sizeof(s_today_lunar_day), "%s%s%s",
                     lunar.IsLeap ? "闰" : "", Lunar_MonthString[lunar.Month],
                     Lunar_DateString[lunar.Date]);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Class schedule                                                      */
/* ------------------------------------------------------------------ */

static void schedule_trim(const char *src, size_t len, char *out, size_t cap)
{
    while (len && (*src == ' ' || *src == '\t')) {
        src++;
        len--;
    }
    while (len && (src[len - 1] == ' ' || src[len - 1] == '\t')) {
        len--;
    }
    if (len > cap - 1) {
        len = cap - 1;
    }
    memcpy(out, src, len);
    out[len] = '\0';
}

/*
 * Config format (identical to the reference firmware):
 *   "430;一,语文,数学,体育,美术,科学,综合;二,数学,语文,...;"
 * The first three digits are the number of morning / afternoon / evening
 * classes; every following segment is one weekday ("一".."日") followed by
 * that day's courses separated by ',' and terminated by ';'.
 */
static void draw_schedule(Adafruit_GFX *g, const tm_t *tm, const char *cfg)
{
    if (!cfg || strlen(cfg) < 4) {
        return;
    }
    const int morning = cfg[0] - '0';
    const int afternoon = cfg[1] - '0';
    const int night = cfg[2] - '0';
    if (morning < 0 || afternoon < 0 || night < 0 ||
        morning > 9 || afternoon > 9 || night > 9) {
        return;
    }
    const int total = morning + afternoon + night;
    if (total <= 0) {
        return;
    }
    const int segments = (morning > 0) + (afternoon > 0) + (night > 0);

    /* Collect the weekday segments. */
    const char *day_start[7];
    size_t day_len[7];
    int days_count = 0;
    const char *p = cfg + 3;
    while (days_count < 7) {
        if (*p == '\0') {
            break;
        }
        if (*p != ';') {
            p++;
            continue;
        }
        const char *seg = p + 1;
        const char *end = strchr(seg, ';');
        /* The reference requires a trailing ';' after every day; accept a
         * missing one on the last day so a slightly short config still works. */
        if (!end) {
            end = seg + strlen(seg);
            if (end == seg) {
                break;
            }
        }
        day_start[days_count] = seg;
        day_len[days_count] = (size_t)(end - seg);
        days_count++;
        if (*end == '\0') {
            break;
        }
        p = end;
    }
    if (days_count == 0) {
        return;
    }

    const int16_t cell_h = (int16_t)((REF_H - TOP_H - HEADER_H - segments * 2) / total);
    const int16_t cell_w = (int16_t)(REF_W / days_count);
    const int16_t margin_left = (int16_t)((REF_W - cell_w * days_count) / 2);

    /* Double red rules above and below the weekday header. */
    GFX_drawFastHLine(g, 0, TOP_H - 1, REF_W, GFX_RED);
    GFX_drawFastHLine(g, 0, TOP_H, REF_W, GFX_RED);
    GFX_drawFastHLine(g, 0, TOP_H + HEADER_H - 1, REF_W, GFX_RED);
    GFX_drawFastHLine(g, 0, TOP_H + HEADER_H, REF_W, GFX_RED);

    int16_t max_y = TOP_H + HEADER_H;
    for (int i = 1; i <= morning; i++) {
        max_y += cell_h;
        GFX_drawFastHLine(g, 0, max_y, REF_W, GFX_BLACK);
    }
    if (afternoon > 0) {
        max_y += 2;
        GFX_drawFastHLine(g, 0, max_y, REF_W, GFX_BLACK);
    }
    for (int i = 1; i <= afternoon; i++) {
        max_y += cell_h;
        GFX_drawFastHLine(g, 0, max_y, REF_W, GFX_BLACK);
    }
    if (night > 0) {
        max_y += 2;
        GFX_drawFastHLine(g, 0, max_y, REF_W, GFX_BLACK);
    }
    for (int i = 1; i <= night; i++) {
        max_y += cell_h;
        GFX_drawFastHLine(g, 0, max_y, REF_W, GFX_BLACK);
    }
    for (int i = 1; i < days_count; i++) {
        GFX_drawFastVLine(g, (int16_t)(cell_w * i + margin_left), TOP_H + HEADER_H,
                          (int16_t)(max_y - HEADER_H - TOP_H), GFX_BLACK);
    }

    char tok[64];
    for (int d = 0; d < days_count; d++) {
        const int16_t cell_x = (int16_t)(cell_w * d + margin_left);
        const char *tok_start = day_start[d];
        const char *tok_end = day_start[d] + day_len[d];
        int ystep = 0;
        int seg_index = 0;
        uint16_t font_color = GFX_BLACK;

        for (;;) {
            const char *comma = memchr(tok_start, ',', (size_t)(tok_end - tok_start));
            const char *end = comma ? comma : tok_end;
            schedule_trim(tok_start, (size_t)(end - tok_start), tok, sizeof(tok));

            if (ystep == 0) {
                if (strcmp(tok, Lunar_DayString[tm->tm_wday % 7]) == 0) {
                    GFX_fillRect(g, cell_x, TOP_H, cell_w, HEADER_H, GFX_RED);
                    font_color = GFX_RED;
                    draw_str_mid(g, F_TEXT, cell_x, cell_w, TOP_H + HEADER_H - 4, tok,
                                 GFX_WHITE, GFX_RED);
                } else {
                    font_color = GFX_BLACK;
                    draw_str_mid(g, F_TEXT, cell_x, cell_w, TOP_H + HEADER_H - 4, tok,
                                 GFX_BLACK, GFX_WHITE);
                }
            } else if (ystep <= total) {
                if (ystep == morning + 1 || ystep == morning + afternoon + 1) {
                    seg_index++;
                }
                const int16_t font_h = (cell_h < 18) ? 12 : 16;
                const uint8_t *font = (cell_h < 18) ? F_SUB : F_TEXT;
                const int16_t baseline = (int16_t)(TOP_H + HEADER_H + cell_h * ystep - 1 -
                                                   (cell_h - 1 - font_h) / 2 + 2 * seg_index);
                draw_str_mid(g, font, cell_x, cell_w, baseline, tok, font_color, GFX_WHITE);
            }

            if (!comma) {
                break;
            }
            tok_start = comma + 1;
            ystep++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Public entry                                                        */
/* ------------------------------------------------------------------ */

void cal42_render(Adafruit_GFX *g, int32_t timestamp, uint8_t week_start,
                  const cal_weather_t *wx, const cal_page_opts_t *opts)
{
    tm_t tm;
    transformTime((uint32_t)timestamp, &tm);
    s_ref_year = tm.tm_year + YEAR0;
    s_ref_mon = tm.tm_mon + 1;
    s_ref_day = tm.tm_mday;

    /* Both strings are filled in by draw_month_grid(); on the class schedule
     * page they stay empty so the header falls back to "星期X", exactly like
     * the reference firmware. */
    s_today_color = GFX_BLACK;
    s_today_lunar_year[0] = '\0';
    s_today_lunar_day[0] = '\0';

    ref_layout_t L = {
        .yearX = 10,
        .yearY = TOP_H - 28,
        .weekX = 10,
        .weekY = TOP_H - 5,
        .lunarYearX = 0,
        .lunarYearY = (TOP_H - 28) / 2,
        .lunarDayX = 0,
        .lunarDayY = TOP_H - 28,
        .cdDayX = 0,
        .cdDayY = TOP_H - 5,
        .headerY = TOP_H,
        .daysY = TOP_H + HEADER_H,
    };

    const bool schedule_mode =
        opts && opts->mode == 1 && opts->schedule && opts->schedule[0];

    if (schedule_mode) {
        draw_schedule(g, &tm, opts->schedule);
    } else {
        draw_month_grid(g, &L, &tm, week_start);
        draw_week_header(g, &L, week_start);
    }

    /* The header block is drawn last: it needs today's colour, and the lunar
     * date / countdown start after the strings whose widths are only known
     * once "2026年11月2日" and "第45周" have been measured. */
    char buf[20];
    int16_t x = L.yearX;
    snprintf(buf, sizeof(buf), "%d", s_ref_year);
    x += str_w(g, F_BIG, buf);
    x += str_w(g, F_TEXT, "年");
    snprintf(buf, sizeof(buf), "%d", s_ref_mon);
    x += str_w(g, F_BIG, buf);
    x += str_w(g, F_TEXT, "月");
    snprintf(buf, sizeof(buf), "%d", s_ref_day);
    x += str_w(g, F_BIG, buf);
    x += str_w(g, F_TEXT, "日");
    L.lunarYearX = x + 10;
    L.lunarDayX = x + 10;

    snprintf(buf, sizeof(buf), "第%d周", iso_week_number(s_ref_year, s_ref_mon, s_ref_day));
    L.cdDayX = L.weekX + str_w(g, F_TEXT, buf);

    draw_year_block(g, &L, &tm);

    if (opts) {
        draw_countdown(g, &L, opts->countdown_label, opts->countdown_date);
    }
    draw_weather(g, wx, opts ? opts->weather_type : 0);
}
