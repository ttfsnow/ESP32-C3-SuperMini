#include "calendar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Adafruit_GFX.h"
#include "Lunar.h"
#include "fonts.h"

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

#define F_WQY9 u8g2_font_wqy9_t_lunar
#define F_WQY12 u8g2_font_wqy12_t_lunar
#define F_HELV14 u8g2_font_helvB14_tn
#define F_HELV18 u8g2_font_helvB18_tn

/* 4.2" 400x300 page, implemented in calendar_42.c (J-Calendar port). */
void cal42_render(Adafruit_GFX *g, int32_t timestamp, uint8_t week_start,
                  const cal_weather_t *wx, const cal_page_opts_t *opts);

typedef struct {
    uint8_t month;
    uint8_t day;
    const char *name;
} festival_t;

static const festival_t SOLAR_FESTIVALS[] = {
    {1, 1, "元旦"},   {2, 14, "情人节"}, {3, 8, "妇女节"},  {3, 12, "植树节"},
    {4, 1, "愚人节"}, {5, 1, "劳动节"},  {5, 4, "青年节"},  {6, 1, "儿童节"},
    {7, 1, "建党节"}, {8, 1, "建军节"},  {9, 10, "教师节"}, {10, 1, "国庆节"},
    {11, 1, "万圣节"}, {12, 24, "平安夜"}, {12, 25, "圣诞节"},
};

static const festival_t LUNAR_FESTIVALS[] = {
    {1, 1, "春节"},   {1, 15, "元宵"}, {2, 2, "龙抬头"}, {5, 5, "端午"},
    {7, 7, "七夕"},   {7, 15, "中元"}, {8, 15, "中秋"},  {9, 9, "重阳"},
    {10, 1, "寒衣"},  {12, 8, "腊八"},
};

/* ------------------------------------------------------------------ */
/* Text helpers                                                        */
/* ------------------------------------------------------------------ */

static int16_t text_width(Adafruit_GFX *g, const uint8_t *font, const char *s)
{
    GFX_setFont(g, font);
    return GFX_getUTF8Width(g, s);
}

static void text_at(Adafruit_GFX *g, const uint8_t *font, int16_t x, int16_t baseline,
                    const char *s, uint16_t fg, uint16_t bg, int align)
{
    GFX_setFont(g, font);
    int16_t w = GFX_getUTF8Width(g, s);
    if (align == 1) {
        x -= w / 2;
    } else if (align == 2) {
        x -= w;
    }
    GFX_setTextColor(g, fg, bg);
    GFX_setCursor(g, x, baseline);
    GFX_printf(g, "%s", s);
}

static void text_top(Adafruit_GFX *g, const uint8_t *font, int16_t size, int16_t x,
                     int16_t top, const char *s, uint16_t fg, uint16_t bg, int align)
{
    text_at(g, font, x, top + size, s, fg, bg, align);
}

static void text_mid(Adafruit_GFX *g, const uint8_t *font, int16_t size, int16_t cx,
                     int16_t cy, const char *s, uint16_t fg, uint16_t bg)
{
    text_at(g, font, cx, cy + size / 2 - 1, s, fg, bg, 1);
}

/* ------------------------------------------------------------------ */
/* Small calendar helpers                                              */
/* ------------------------------------------------------------------ */

static uint8_t days_in_month(int year, int month)
{
    static const uint8_t d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 31;
    }
    if (month == 2 && (year % 4 == 0) && (year % 100 != 0 || year % 400 == 0)) {
        return 29;
    }
    return d[month - 1];
}

static bool festival_for(uint16_t year, uint8_t month, uint8_t day, uint8_t weekday,
                         struct Lunar_Date *lunar, char *out)
{
    for (size_t i = 0; i < sizeof(LUNAR_FESTIVALS) / sizeof(LUNAR_FESTIVALS[0]); i++) {
        if (!lunar->IsLeap && lunar->Month == LUNAR_FESTIVALS[i].month &&
            lunar->Date == LUNAR_FESTIVALS[i].day) {
            strcpy(out, LUNAR_FESTIVALS[i].name);
            return true;
        }
    }
    if (weekday == 0 && month == 5 && day >= 8 && day <= 14) {
        strcpy(out, "母亲节");
        return true;
    }
    if (weekday == 0 && month == 6 && day >= 15 && day <= 21) {
        strcpy(out, "父亲节");
        return true;
    }
    if (weekday == 4 && month == 11 && day >= 22 && day <= 28) {
        strcpy(out, "感恩节");
        return true;
    }
    for (size_t i = 0; i < sizeof(SOLAR_FESTIVALS) / sizeof(SOLAR_FESTIVALS[0]); i++) {
        if (month == SOLAR_FESTIVALS[i].month && day == SOLAR_FESTIVALS[i].day) {
            strcpy(out, SOLAR_FESTIVALS[i].name);
            return true;
        }
    }
    uint8_t jq_day = 0;
    if (GetJieQi(year, month, day, &jq_day) && jq_day == day) {
        uint8_t jq = (uint8_t)((month - 1) * 2);
        if (day >= 15) {
            jq++;
        }
        strcpy(out, JieQiStr[jq]);
        if (jq == 6) {
            strcat(out, "节");
        }
        return true;
    }
    if (!lunar->IsLeap && lunar->Month == 12 && lunar->Date >= 29) {
        struct devtm today = {year, month, day, 12, 0, 0, weekday};
        uint32_t next = transformTimeStruct(&today) + 86400;
        struct devtm next_tm;
        struct Lunar_Date next_lunar;
        transformTime(next, &next_tm);
        LUNAR_SolarToLunar(&next_lunar, next_tm.tm_year + YEAR0, next_tm.tm_mon + 1, next_tm.tm_mday);
        if (next_lunar.Month == 1 && next_lunar.Date == 1) {
            strcpy(out, "除夕");
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Seven segment digits (from the nRF5 reference firmware)             */
/* ------------------------------------------------------------------ */

// clang-format off
static void draw_7number(Adafruit_GFX *gfx, int16_t n, uint16_t xLoc, uint16_t yLoc, int16_t cS, uint16_t fC, uint16_t bC, int16_t nD)
{
    uint16_t num = abs(n), i, t, w, col, h, a, b, j = 1, d = 0, S2 = 5 * cS, S3 = 2 * cS, S4 = 7 * cS, x1 = cS + 1, x2 = S3 + S2 + 1, y1 = yLoc + x1, y3 = yLoc + S3 + S4 + 1;
    uint16_t seg[7][3] = {{x1, yLoc, 1}, {x2, y1, 0}, {x2, y3 + x1, 0}, {x1, (2 * y3) - yLoc, 1}, {0, y3 + x1, 0}, {0, y1, 0}, {x1, y3, 1}};
    uint8_t nums[12] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F, 0x00, 0x40}, c = (c = abs(cS)) > 10 ? 10 : (c < 1) ? 1 : c, cnt = (cnt = abs(nD)) > 10 ? 10 : (cnt < 1) ? 1 : cnt;
    for (xLoc += cnt * (d = S2 + (3 * S3) + 2); cnt > 0; cnt--) {
        for (i = (num > 9) ? num % 10 : ((!cnt) && (n < 0)) ? 11 : ((nD < 0) && (!num)) ? 10 : num, xLoc -= d, num /= 10, j = 0; j < 7; ++j) {
            col = (nums[i] & (1 << j)) ? fC : bC;
            if (seg[j][2])
                for (w = S2, t = seg[j][1] + S3, h = seg[j][1] + cS, a = xLoc + seg[j][0] + cS, b = seg[j][1]; b < h; b++, a--, w += 2)
                    GFX_drawFastHLine(gfx, a, b, w, col);
            else
                for (w = S4, t = xLoc + seg[j][0] + S3, h = xLoc + seg[j][0] + cS, b = xLoc + seg[j][0], a = seg[j][1] + cS; b < h; b++, a--, w += 2)
                    GFX_drawFastVLine(gfx, b, a, w, col);
            for (; b < t; b++, a++, w -= 2)
                seg[j][2] ? GFX_drawFastHLine(gfx, a, b, w, col) : GFX_drawFastVLine(gfx, b, a, w, col);
        }
    }
}
// clang-format on

static void draw_temp_value(Adafruit_GFX *g, int16_t cx, int16_t top, int16_t scale,
                            int8_t temp, bool red_ok)
{
    uint16_t color = red_ok ? GFX_RED : GFX_BLACK;
    int16_t digit_w = 2 * (11 * scale + 2) - 2 * scale;
    int16_t minus_w = temp < 0 ? scale * 5 : 0;
    int16_t ring_w = scale * 9;
    int16_t total_w = digit_w + minus_w + ring_w;
    int16_t x = cx - total_w / 2;

    if (temp < 0) {
        GFX_fillRect(g, x, top + 9 * scale, 4 * scale, scale, color);
        x += minus_w;
    }
    draw_7number(g, abs(temp), x, top, scale, color, GFX_WHITE, 2);

    int16_t ring_x = x + digit_w + 3;
    GFX_drawCircle(g, ring_x, top + 2 * scale, MAX(1, scale), color);
    text_at(g, F_WQY9, ring_x + 2 * scale + 1, top + 9 * scale, "C", color, GFX_WHITE, 0);
}

/* ------------------------------------------------------------------ */
/* Weather icons                                                       */
/* ------------------------------------------------------------------ */

static int weather_category(uint16_t icon)
{
    if ((icon >= 400 && icon < 500)) {
        return 1; /* snow */
    }
    if ((icon >= 300 && icon < 400)) {
        return 2; /* rain */
    }
    if ((icon >= 500 && icon < 700)) {
        return 3; /* fog / haze */
    }
    if (icon == 100 || icon == 150 || icon == 900) {
        return 0; /* sun */
    }
    return 4; /* cloud */
}

static void draw_weather_icon(Adafruit_GFX *g, int16_t x, int16_t y, int16_t size,
                              uint16_t icon, bool red_ok)
{
    int cat = weather_category(icon);
    int16_t cx = x + size / 2;
    int16_t cy = y + size / 2;
    uint16_t accent = red_ok ? GFX_RED : GFX_BLACK;

    if (cat == 0) {
        static const int8_t DIR[8][2] = {{0, -1}, {1, -1}, {1, 0}, {1, 1},
                                         {0, 1},  {-1, 1}, {-1, 0}, {-1, -1}};
        int16_t r = MAX(2, size * 20 / 100);
        GFX_fillCircle(g, cx, cy, r, accent);
        int16_t inner = size * 27 / 100;
        int16_t outer = size * 44 / 100;
        for (int i = 0; i < 8; i++) {
            GFX_drawLine(g, cx + DIR[i][0] * inner, cy + DIR[i][1] * inner,
                         cx + DIR[i][0] * outer, cy + DIR[i][1] * outer, accent);
        }
        return;
    }

    if (cat == 3) {
        for (int i = 0; i < 3; i++) {
            int16_t yy = y + size * (32 + i * 18) / 100;
            GFX_drawFastHLine(g, x + size * 12 / 100, yy, size * 62 / 100, GFX_BLACK);
        }
        return;
    }

    int16_t cw = size * 72 / 100;
    int16_t ch = size * 34 / 100;
    int16_t cx0 = x + (size - cw) / 2;
    int16_t cy0 = y + size * 30 / 100;
    GFX_fillCircle(g, cx0 + cw * 28 / 100, cy0 + ch * 55 / 100, ch * 58 / 100, GFX_BLACK);
    GFX_fillCircle(g, cx0 + cw * 62 / 100, cy0 + ch * 30 / 100, ch * 80 / 100, GFX_BLACK);
    GFX_fillCircle(g, cx0 + cw * 86 / 100, cy0 + ch * 60 / 100, ch * 50 / 100, GFX_BLACK);
    GFX_fillRect(g, cx0 + cw * 20 / 100, cy0 + ch * 56 / 100, cw * 68 / 100, ch * 44 / 100, GFX_BLACK);

    if (cat == 2) {
        for (int i = 0; i < 3; i++) {
            int16_t rx = cx0 + cw * (30 + i * 20) / 100;
            GFX_drawLine(g, rx, y + size * 78 / 100, rx - size * 6 / 100, y + size * 94 / 100, GFX_BLACK);
        }
    } else if (cat == 1) {
        for (int i = 0; i < 3; i++) {
            int16_t sx = cx0 + cw * (30 + i * 20) / 100;
            GFX_fillCircle(g, sx, y + size * 86 / 100, MAX(1, size * 4 / 100), GFX_BLACK);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Weather panels                                                      */
/* ------------------------------------------------------------------ */

/* Placeholder shown when no weather data is available. Keeps the layout stable
 * instead of leaving an empty hole. */
static void draw_weather_placeholder(Adafruit_GFX *g, int16_t x, int16_t y,
                                     int16_t w, int16_t h, bool vertical, bool red_ok)
{
    if (vertical) {
        int16_t icon = MIN(w - 6, 30);
        int16_t cx = x + w / 2;
        draw_weather_icon(g, cx - icon / 2, y, icon, 104, red_ok);
        int16_t top = y + icon + 8;
        GFX_fillRect(g, cx - 12, top, 24, 3, red_ok ? GFX_RED : GFX_BLACK);
        top += 14;
        text_mid(g, F_WQY9, 9, cx, top, "-%", GFX_BLACK, GFX_WHITE);
        top += 14;
        text_mid(g, F_WQY9, 9, cx, top, "-/-", GFX_BLACK, GFX_WHITE);
        top += 18;
        GFX_drawFastHLine(g, x + 2, top, w - 4, GFX_BLACK);
        top += 10;
        for (int i = 0; i < 2 && top < y + h; i++) {
            text_mid(g, F_WQY9, 9, cx, top, "-/-", GFX_BLACK, GFX_WHITE);
            top += 16;
        }
    } else {
        int16_t icon = MIN(h - 10, 26);
        draw_weather_icon(g, x, y + 2, icon, 104, red_ok);
        GFX_fillRect(g, x + icon + 10, y + 10, 26, 3,
                     red_ok ? GFX_RED : GFX_BLACK);
        text_top(g, F_WQY9, 9, x, y + h - 14, "-%  -/-", GFX_BLACK, GFX_WHITE, 0);
        text_top(g, F_WQY9, 9, x + w / 2, y + h - 14, "-/-", GFX_BLACK, GFX_WHITE, 1);
        text_top(g, F_WQY9, 9, x + w, y + h - 14, "-/-", GFX_BLACK, GFX_WHITE, 2);
    }
}

static void draw_weather_side(Adafruit_GFX *g, int16_t x, int16_t y, int16_t w, int16_t h,
                              const cal_weather_t *wx, bool red_ok)
{
    if (!wx->valid) {
        draw_weather_placeholder(g, x, y, w, h, true, red_ok);
        return;
    }
    int16_t cx = x + w / 2;
    int16_t icon = MIN(w - 6, 30);
    char buf[24];

    draw_weather_icon(g, cx - icon / 2, y, icon, wx->icon, red_ok);
    int16_t top = y + icon + 4;
    draw_temp_value(g, cx, top, 2, wx->temp, red_ok);

    int16_t ty = top + 40 + 8;
    snprintf(buf, sizeof(buf), "%d%%", (int)wx->humidity);
    text_mid(g, F_WQY9, 9, cx, ty, buf, GFX_BLACK, GFX_WHITE);
    ty += 13;
    if (wx->forecast_count > 0) {
        snprintf(buf, sizeof(buf), "%d/%d", (int)wx->high[0], (int)wx->low[0]);
        text_mid(g, F_WQY9, 9, cx, ty, buf, GFX_BLACK, GFX_WHITE);
        ty += 16;
    }

    GFX_drawFastHLine(g, x + 2, ty, w - 4, GFX_BLACK);
    ty += 7;

    for (uint8_t i = 1; i < wx->forecast_count && i < 3; i++) {
        snprintf(buf, sizeof(buf), "%d/%d", wx->fmonth[i], wx->fday[i]);
        text_at(g, F_WQY9, x, ty + 9, buf, red_ok ? GFX_RED : GFX_BLACK, GFX_WHITE, 0);
        int16_t isz = 13;
        draw_weather_icon(g, x + 38, ty, isz, wx->icons[i], red_ok);
        snprintf(buf, sizeof(buf), "%d/%d", (int)wx->high[i], (int)wx->low[i]);
        text_at(g, F_WQY9, x + w, ty + 9, buf, GFX_BLACK, GFX_WHITE, 2);
        ty += 20;
    }
}

static void draw_weather_bottom(Adafruit_GFX *g, int16_t x, int16_t y, int16_t w, int16_t h,
                                const cal_weather_t *wx, bool red_ok)
{
    if (!wx->valid) {
        draw_weather_placeholder(g, x, y, w, h, false, red_ok);
        return;
    }
    int16_t left_w = w * 42 / 100;
    char buf[24];

    int16_t icon = MIN(h - 16, 40);
    draw_weather_icon(g, x, y + 4, icon, wx->icon, red_ok);
    draw_temp_value(g, x + icon + 6 + 27, y + 4, 2, wx->temp, red_ok);
    snprintf(buf, sizeof(buf), "%d%%  %d/%d", (int)wx->humidity,
             (int)wx->forecast_count ? (int)wx->high[0] : 0,
             (int)wx->forecast_count ? (int)wx->low[0] : 0);
    text_top(g, F_WQY9, 9, x, y + h - 14, buf, GFX_BLACK, GFX_WHITE, 0);

    int16_t col_x = x + left_w;
    GFX_drawDottedLine(g, col_x - 5, y + 4, col_x - 5, y + h - 4, GFX_BLACK, 1, 2);
    int16_t col_w = (w - left_w) / 3;
    for (uint8_t i = 0; i < wx->forecast_count && i < 3; i++) {
        int16_t ccx = col_x + col_w * i + col_w / 2;
        snprintf(buf, sizeof(buf), "%d/%d", wx->fmonth[i], wx->fday[i]);
        text_top(g, F_WQY9, 9, ccx, y + 4, buf, red_ok ? GFX_RED : GFX_BLACK, GFX_WHITE, 1);
        draw_weather_icon(g, ccx - 8, y + 18, 16, wx->icons[i], red_ok);
        snprintf(buf, sizeof(buf), "%d/%d", (int)wx->high[i], (int)wx->low[i]);
        text_top(g, F_WQY9, 9, ccx, y + 40, buf, GFX_BLACK, GFX_WHITE, 1);
    }
}

/* 4.2" weather bar, one single row: icon + temperature, humidity, today's
 * high/low and a two day outlook. Fewer items but everything is drawn with the
 * 16 px Chinese glyphs so it stays readable. */
static void draw_weather_bar(Adafruit_GFX *g, int16_t x, int16_t y, int16_t w, int16_t h,
                             const cal_weather_t *wx, bool red_ok)
{
    char buf[24];
    uint16_t accent = red_ok ? GFX_RED : GFX_BLACK;
    int16_t icon = MIN(h - 2, 26);
    int16_t cy = y + h / 2;

    draw_weather_icon(g, x, y + (h - icon) / 2, icon,
                      wx->valid ? wx->icon : 104, red_ok);

    int16_t tx = x + icon + 6;
    if (wx->valid) {
        snprintf(buf, sizeof(buf), "%d", (int)wx->temp);
        text_at(g, F_HELV18, tx, cy + 7, buf, accent, GFX_WHITE, 0);
        int16_t deg_x = tx + text_width(g, F_HELV18, buf) + 3;
        GFX_drawCircle(g, deg_x + 2, cy - 7, 1, accent);
        text_at(g, F_WQY12, deg_x + 6, cy + 2, "C", accent, GFX_WHITE, 0);
        tx = deg_x + 18;
    } else {
        text_at(g, F_WQY12, tx, cy + 5, "--", accent, GFX_WHITE, 0);
        tx += 26;
    }

    snprintf(buf, sizeof(buf), wx->valid ? "%d%%" : "--%%", (int)wx->humidity);
    text_at(g, F_WQY12, tx, cy + 5, buf, GFX_BLACK, GFX_WHITE, 0);
    tx += 36;

    snprintf(buf, sizeof(buf), wx->valid && wx->forecast_count > 0 ? "%d/%d" : "--/--",
             wx->valid ? (int)wx->high[0] : 0, wx->valid ? (int)wx->low[0] : 0);
    text_at(g, F_WQY12, tx, cy + 5, buf, GFX_BLACK, GFX_WHITE, 0);
    tx += 54;

    GFX_drawDottedLine(g, tx, y + 3, tx, y + h - 3, GFX_BLACK, 1, 2);
    tx += 10;

    for (uint8_t i = 0; i < 2; i++) {
        bool has = wx->valid && i < wx->forecast_count;
        if (has) {
            snprintf(buf, sizeof(buf), "%d/%d", (int)wx->fmonth[i], (int)wx->fday[i]);
        } else {
            snprintf(buf, sizeof(buf), "--/--");
        }
        text_at(g, F_WQY12, tx, cy + 1, buf, accent, GFX_WHITE, 0);
        draw_weather_icon(g, tx + 34, y + (h - 14) / 2, 14, has ? wx->icons[i] : 104, red_ok);

        if (has) {
            snprintf(buf, sizeof(buf), "%d/%d", (int)wx->high[i], (int)wx->low[i]);
        } else {
            snprintf(buf, sizeof(buf), "--/--");
        }
        text_at(g, F_WQY12, tx + 50, cy + 5, buf, GFX_BLACK, GFX_WHITE, 0);
        tx += 100;
    }
}

static void draw_weather_strip(Adafruit_GFX *g, int16_t x, int16_t y, int16_t w, int16_t h,
                               const cal_weather_t *wx, bool red_ok)
{
    if (!wx->valid) {
        draw_weather_placeholder(g, x, y, w, h, false, red_ok);
        return;
    }
    char buf[24];
    int16_t icon = MIN(h - 4, 18);
    draw_weather_icon(g, x, y + (h - icon) / 2, icon, wx->icon, red_ok);
    draw_temp_value(g, x + icon + 6 + 22, y + (h - 20) / 2, 1, wx->temp, red_ok);
    if (wx->forecast_count > 0) {
        snprintf(buf, sizeof(buf), "%d/%d", (int)wx->high[0], (int)wx->low[0]);
        text_at(g, F_WQY9, x + w, y + h / 2 + 4, buf, GFX_BLACK, GFX_WHITE, 2);
    }
}

/* 5x7 ASCII font (A-Z, 0-9, '.', space) for large status pages. The bundled
 * wqy fonts only carry a small Chinese subset plus ASCII, and helv is digits only. */
static const uint8_t ASCII_5X7[][7] = {
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C},
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0C},
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
    {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
    {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x14,0x04,0x04,0x04,0x1F},
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}, {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
};

static int16_t ascii5x7_width(const char *s, int16_t scale)
{
    return (int16_t)strlen(s) * 6 * scale;
}

static void draw_ascii5x7(Adafruit_GFX *g, int16_t x, int16_t top, const char *s,
                          int16_t scale, uint16_t color)
{
    for (const char *p = s; *p; p++) {
        int idx = -1;
        if (*p >= 'A' && *p <= 'Z') {
            idx = *p - 'A';
        } else if (*p >= '0' && *p <= '9') {
            idx = 26 + (*p - '0');
        } else if (*p == '.') {
            idx = 36;
        } else if (*p == ' ') {
            idx = 37;
        }
        if (idx >= 0) {
            for (int row = 0; row < 7; row++) {
                for (int col = 0; col < 5; col++) {
                    if (ASCII_5X7[idx][row] & (1 << (4 - col))) {
                        GFX_fillRect(g, x + col * scale, top + row * scale, scale, scale, color);
                    }
                }
            }
        }
        x += 6 * scale;
    }
}

static void draw_ascii_center(Adafruit_GFX *g, int16_t cx, int16_t top, const char *s,
                              int16_t scale, uint16_t color)
{
    int16_t w = ascii5x7_width(s, scale);
    draw_ascii5x7(g, cx - w / 2, top, s, scale, color);
}

/* Compact 3x7 digits used on very narrow panels (104 px wide). Tall and narrow,
 * so two digits still fit a ~14 px calendar cell. */
static const uint8_t DIGIT_3X7[10][7] = {
    {0x7,0x5,0x5,0x5,0x5,0x5,0x7}, {0x2,0x6,0x2,0x2,0x2,0x2,0x7},
    {0x7,0x1,0x1,0x7,0x4,0x4,0x7}, {0x7,0x1,0x1,0x7,0x1,0x1,0x7},
    {0x5,0x5,0x5,0x7,0x1,0x1,0x1}, {0x7,0x4,0x4,0x7,0x1,0x1,0x7},
    {0x7,0x4,0x4,0x7,0x5,0x5,0x7}, {0x7,0x1,0x1,0x2,0x2,0x2,0x2},
    {0x7,0x5,0x5,0x7,0x5,0x5,0x7}, {0x7,0x5,0x5,0x7,0x1,0x1,0x7},
};

static int16_t small_number_width(int16_t value, int16_t scale)
{
    int16_t digits = value >= 10 ? 2 : 1;
    return digits * 3 * scale + (digits - 1);
}

static void draw_small_number(Adafruit_GFX *g, int16_t cx, int16_t cy, int16_t value,
                              uint16_t color, int16_t scale)
{
    char buf[4];
    snprintf(buf, sizeof(buf), "%d", value);
    int16_t total = small_number_width(value, scale);
    int16_t x = cx - total / 2;
    int16_t y = cy - 7 * scale / 2;
    for (size_t n = 0; n < strlen(buf); n++) {
        uint8_t d = (uint8_t)(buf[n] - '0');
        if (d > 9) {
            continue;
        }
        for (int row = 0; row < 7; row++) {
            for (int col = 0; col < 3; col++) {
                if (DIGIT_3X7[d][row] & (1 << (2 - col))) {
                    GFX_fillRect(g, x + col * scale, y + row * scale, scale, scale, color);
                }
            }
        }
        x += 3 * scale + 1;
    }
}

static void fill_pill(Adafruit_GFX *g, int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color)
{
    if (w < 4 || h < 4) {
        GFX_fillRect(g, x, y, MAX(w, 1), MAX(h, 1), color);
        return;
    }
    GFX_fillRoundRect(g, x, y, w, h, 3, color);
}

/* ------------------------------------------------------------------ */
/* Calendar page                                                       */
/* ------------------------------------------------------------------ */

static void draw_calendar_page(Adafruit_GFX *g, int16_t w, int16_t h, const tm_t *tm,
                               struct Lunar_Date *lunar, const cal_weather_t *wx,
                               uint8_t week_start, bool red_ok)
{
    const bool landscape = (w >= 240) && ((int32_t)w * 100 >= (int32_t)h * 125);
    const bool big_portrait = (w >= 300) && (h > w);
    const bool wide42 = landscape && w >= 360 && h >= 280;
    cal_weather_t empty_wx = {0};
    if (!wx) {
        wx = &empty_wx;
    }
    /* Weather area is always reserved on roomy panels; without data it shows
     * "-" placeholders instead of disappearing. */
    const bool has_weather = landscape || big_portrait || (w >= 150 && h >= 180);
    const int16_t m = w < 140 ? 2 : (w < 260 ? 4 : 6);

    int16_t cal_w = w;
    int16_t cal_h = h;
    int16_t side_x = 0, side_w = 0, panel_y = 0, panel_h = 0, strip_y = 0, strip_h = 0;
    if (has_weather) {
        if (wide42) {
            /* 4.2" 400x300: full-width reference-style calendar with a single
             * row weather bar along the bottom edge. A one-row bar plus a
             * one-row header releases enough height to keep the date and the
             * lunar line apart inside each cell. */
            panel_h = 33;
            cal_h = h - panel_h - m;
            panel_y = h - panel_h;
        } else if (landscape) {
            side_w = (int16_t)(w * 30 / 100);
            cal_w = w - side_w - m;
            side_x = w - side_w;
        } else if (big_portrait) {
            panel_h = (int16_t)(h * 27 / 100);
            cal_h = h - panel_h - m;
            panel_y = h - panel_h;
        } else {
            strip_h = 34;
            cal_h = h - strip_h - m;
            strip_y = h - strip_h;
        }
    }

    const int16_t x0 = m;
    const int16_t grid_w = cal_w - 2 * m;
    const int16_t header_top = m;
    const bool tight = w < 150;
    const int16_t week_h = wide42 ? 20 : (w < 150 ? 14 : (w < 240 ? 14 : (w < 320 ? 22 : 26)));
    const uint8_t *week_font = w < 240 ? F_WQY9 : F_WQY12;
    const int16_t week_size = w < 240 ? 9 : 12;
    const int16_t header_h = tight ? 50 : (wide42 ? 22 : (w < 240 ? 35 : 37));
    const int16_t week_y = header_top + header_h + 2;
    const int16_t grid_top = week_y + week_h;
    const int16_t grid_h = cal_h - m - grid_top;
    if (grid_h <= 8 || grid_w <= 0) {
        return;
    }

    /* Header. */
    char buf[64];
    char lunar_buf[48];
    char gz[24];
    if (w < 240) {
        /* Same typography idea as the reference compact layout: big red digits
         * with smaller Chinese units. 2026 + 年 + 10 + 月 fits in ~100 px. */
        int16_t hx = x0;
        snprintf(buf, sizeof(buf), "%d", (int)(tm->tm_year + YEAR0));
        text_top(g, F_HELV14, 14, hx, header_top, buf, GFX_RED, GFX_WHITE, 0);
        hx += text_width(g, F_HELV14, buf);
        text_top(g, F_WQY12, 12, hx, header_top + 2, "年", GFX_BLACK, GFX_WHITE, 0);
        hx += text_width(g, F_WQY12, "年");
        snprintf(buf, sizeof(buf), "%d", (int)(tm->tm_mon + 1));
        text_top(g, F_HELV14, 14, hx, header_top, buf, GFX_RED, GFX_WHITE, 0);
        hx += text_width(g, F_HELV14, buf);
        text_top(g, F_WQY12, 12, hx, header_top + 2, "月", GFX_BLACK, GFX_WHITE, 0);
    } else {
        int16_t hx = x0;
        snprintf(buf, sizeof(buf), "%d", (int)(tm->tm_year + YEAR0));
        text_top(g, F_HELV18, 18, hx, header_top, buf, GFX_RED, GFX_WHITE, 0);
        hx += text_width(g, F_HELV18, buf);
        text_top(g, F_WQY12, 12, hx, header_top + 6, "年", GFX_BLACK, GFX_WHITE, 0);
        hx += text_width(g, F_WQY12, "年");
        snprintf(buf, sizeof(buf), "%d", (int)(tm->tm_mon + 1));
        text_top(g, F_HELV18, 18, hx, header_top, buf, GFX_RED, GFX_WHITE, 0);
        hx += text_width(g, F_HELV18, buf);
        text_top(g, F_WQY12, 12, hx, header_top + 6, "月", GFX_BLACK, GFX_WHITE, 0);
    }

    snprintf(lunar_buf, sizeof(lunar_buf), "%s%s%s", lunar->IsLeap ? "闰" : "",
             Lunar_MonthString[lunar->Month], Lunar_DateString[lunar->Date]);
    snprintf(gz, sizeof(gz), "%s%s年", Lunar_StemStrig[LUNAR_GetStem(lunar)],
             Lunar_BranchStrig[LUNAR_GetBranch(lunar)]);
    if (wide42) {
        /* Single header row: year/month on the left, lunar date right aligned,
         * so the month grid gets one extra line of height. */
        char combined[80];
        snprintf(combined, sizeof(combined), "%s %s", gz, lunar_buf);
        int16_t lw = text_width(g, F_WQY12, combined);
        if (lw > grid_w - 120) {
            snprintf(combined, sizeof(combined), "%s", lunar_buf);
        }
        text_at(g, F_WQY12, x0 + grid_w, header_top + 16, combined, GFX_BLACK,
                GFX_WHITE, 2);
    } else if (tight) {
        /* 2.13" portrait: keep lunar year and lunar date on separate lines so
         * both stay readable (same spirit as the reference compact layout). */
        text_top(g, F_WQY12, 12, x0, header_top + 18, gz, GFX_BLACK, GFX_WHITE, 0);
        text_top(g, F_WQY12, 12, x0, header_top + 34, lunar_buf, GFX_BLACK, GFX_WHITE, 0);
    } else {
        char combined[80];
        snprintf(combined, sizeof(combined), "%s  %s", gz, lunar_buf);
        const char *line = text_width(g, F_WQY12, combined) <= grid_w ? combined : lunar_buf;
        text_top(g, F_WQY12, 12, x0, header_top + (w < 240 ? 19 : 21), line,
                 GFX_BLACK, GFX_WHITE, 0);
    }

    /* Weekday strip. */
    const uint8_t days = days_in_month(tm->tm_year + YEAR0, tm->tm_mon + 1);
    const uint8_t first_wd = day_of_week_get(tm->tm_mon + 1, 1, tm->tm_year + YEAR0);
    const int16_t adjusted_first = (first_wd - week_start + 7) % 7;
    const uint8_t rows = (uint8_t)((adjusted_first + days + 6) / 7);

    for ( int i = 0; i < 7; i++) {
        uint8_t wd = (uint8_t)((week_start + i) % 7);
        int16_t cw = i == 6 ? grid_w - (grid_w / 7) * 6 : grid_w / 7;
        int16_t cx = x0 + (grid_w / 7) * i;
        uint16_t bg = (wd == 0 || wd == 6) ? GFX_RED : GFX_BLACK;
        GFX_fillRect(g, cx, week_y, cw, week_h, bg);
        text_mid(g, week_font, week_size, cx + cw / 2, week_y + week_h / 2, Lunar_DayString[wd],
                 GFX_WHITE, bg);
    }

    const int16_t bw = grid_w / 7;

    /* Grid lines on roomy panels. */
    if (bw >= 22) {
        for (uint8_t r = 1; r < rows; r++) {
            int16_t yy = grid_top + (int32_t)grid_h * r / rows;
            GFX_drawDottedLine(g, x0, yy, x0 + grid_w - 1, yy, GFX_BLACK, 1, 2);
        }
        for (int i = 1; i < 7; i++) {
            int16_t xx = x0 + bw * i;
            GFX_drawDottedLine(g, xx, grid_top, xx, grid_top + grid_h - 1, GFX_BLACK, 1, 2);
        }
    }

    const bool tiny_numbers = bw < 15;
    const uint8_t *num_font = bw >= 30 ? F_HELV18 : (bw >= 20 ? F_WQY12 : F_WQY9);
    const int16_t num_size = bw >= 30 ? 18 : (bw >= 20 ? 12 : 9);
    const bool show_cell_lunar = bw >= 28;
    /* The 4.2" grid is only ~34 px tall; the 12 pt glyphs (16 px) used to
     * collide with the date. Use the 9 pt subset there (12 px glyphs), which is
     * what the reference firmware does on 400x300 panels as well. */
    const uint8_t *lunar_font = wide42 ? F_WQY9 : F_WQY12;
    const int16_t lunar_size = wide42 ? 9 : 12;

    for (uint8_t i = 0; i < days; i++) {
        int16_t offset = i + adjusted_first;
        int16_t col = offset % 7;
        int16_t row = offset / 7;
        int16_t cw = col == 6 ? grid_w - bw * 6 : bw;
        int16_t cx = x0 + col * bw;
        int16_t cy = grid_top + (int16_t)((int32_t)grid_h * row / rows);
        int16_t ch = (int16_t)((int32_t)grid_h * (row + 1) / rows) - (cy - grid_top);
        int16_t center_y = cy + ch * (wide42 ? 24 : (show_cell_lunar ? 34 : 50)) / 100;

        uint8_t wd = day_of_week_get(tm->tm_mon + 1, i + 1, tm->tm_year + YEAR0);
        bool weekend = (wd == 0 || wd == 6);
        bool is_today = (i + 1) == tm->tm_mday;

        snprintf(buf, sizeof(buf), "%d", i + 1);
        if (tiny_numbers) {
            int16_t snw = small_number_width(i + 1, 2);
            if (is_today) {
                int16_t pw = MIN(cw - 1, snw + 4);
                int16_t ph = 18;
                fill_pill(g, cx + cw / 2 - pw / 2, center_y - ph / 2, pw, ph, GFX_RED);
                draw_small_number(g, cx + cw / 2, center_y, i + 1, GFX_WHITE, 2);
            } else {
                draw_small_number(g, cx + cw / 2, center_y, i + 1,
                                  weekend ? GFX_RED : GFX_BLACK, 2);
            }
        } else if (is_today) {
            int16_t nw = text_width(g, num_font, buf);
            if (bw >= 22) {
                /* Reference firmware marks today with a filled red circle. */
                int16_t cr = num_size / 2 + 4;
                if (2 * cr + 2 > ch) {
                    cr = (ch - 2) / 2;
                }
                GFX_fillCircle(g, cx + cw / 2, center_y, cr, GFX_RED);
                text_mid(g, num_font, num_size, cx + cw / 2, center_y, buf,
                         GFX_WHITE, GFX_RED);
            } else {
                int16_t pw = MIN(cw - 1, nw + 6);
                int16_t ph = num_size + 4;
                fill_pill(g, cx + cw / 2 - pw / 2, center_y - ph / 2, pw, ph, GFX_RED);
                text_mid(g, num_font, num_size, cx + cw / 2, center_y, buf, GFX_WHITE, GFX_RED);
            }
        } else {
            text_mid(g, num_font, num_size, cx + cw / 2, center_y, buf,
                     weekend ? GFX_RED : GFX_BLACK, GFX_WHITE);
        }

        if (show_cell_lunar) {
            struct Lunar_Date cell_lunar;
            LUNAR_SolarToLunar(&cell_lunar, tm->tm_year + YEAR0, tm->tm_mon + 1, i + 1);

            char fest[12] = {0};
            bool has_fest = festival_for(tm->tm_year + YEAR0, tm->tm_mon + 1, i + 1, wd,
                                         &cell_lunar, fest);
            /* Cell label fallback chain: the longest text is dropped to a
             * shorter variant instead of disappearing (which used to look like
             * "the lunar text is missing" on some cells). */
            char full[20];
            char date_only[8];
            char month_only[8];
            snprintf(date_only, sizeof(date_only), "%s", Lunar_DateString[cell_lunar.Date]);
            snprintf(month_only, sizeof(month_only), "%s%s",
                     Lunar_MonthLeapString[cell_lunar.IsLeap],
                     Lunar_MonthString[cell_lunar.Month]);
            if (cell_lunar.Date == 1) {
                snprintf(full, sizeof(full), "%s", month_only);
            } else if (wide42) {
                /* 400 px panels: the header already shows the lunar month, so
                 * two characters keep the cell clean and readable. */
                snprintf(full, sizeof(full), "%s", date_only);
            } else {
                snprintf(full, sizeof(full), "%s%s", month_only, Lunar_DateString[cell_lunar.Date]);
            }
            const char *label = full;
            bool is_fest = false;
            if (has_fest && text_width(g, lunar_font, fest) <= cw - 2) {
                label = fest;
                is_fest = true;
            }
            if (text_width(g, lunar_font, label) > cw - 2) {
                /* Still too wide: fall back to the day only, then the month. */
                if (!is_fest) {
                    label = date_only;
                    if (text_width(g, lunar_font, label) > cw - 2) {
                        label = month_only;
                    }
                }
            }
            if (label[0] && text_width(g, lunar_font, label) <= cw - 2) {
                text_at(g, lunar_font, cx + cw / 2,
                        cy + ch * (wide42 ? 60 : 57) / 100 + lunar_size, label,
                        is_fest ? GFX_RED : GFX_BLACK, GFX_WHITE, 1);
            }
        }
    }

    /* Weather areas. */
    if (has_weather) {
        if (wide42) {
            GFX_drawFastHLine(g, m, panel_y - m / 2, w - 2 * m, GFX_BLACK);
            draw_weather_bar(g, m, panel_y + m / 2, w - 2 * m, panel_h - m, wx, red_ok);
        } else if (landscape) {
            GFX_drawFastVLine(g, side_x - m / 2, m, h - 2 * m, GFX_BLACK);
            draw_weather_side(g, side_x + m, m + 2, side_w - 2 * m, h - 2 * m - 4, wx, red_ok);
        } else if (big_portrait) {
            GFX_drawFastHLine(g, m, panel_y - m / 2, w - 2 * m, GFX_BLACK);
            draw_weather_bottom(g, m, panel_y + m / 2, w - 2 * m, panel_h - m, wx, red_ok);
        } else {
            GFX_drawDottedLine(g, m, strip_y - m / 2, w - m - 1, strip_y - m / 2, GFX_BLACK, 1, 2);
            draw_weather_strip(g, m, strip_y, w - 2 * m, strip_h, wx, red_ok);
        }
    }
}

static void invert_bytes(uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        data[i] = (uint8_t)~data[i];
    }
}

void calendar_render(uint8_t *black, uint8_t *color, uint16_t panel_w, uint16_t panel_h,
                     uint8_t rotation, int32_t timestamp, uint8_t week_start,
                     const cal_weather_t *weather)
{
    calendar_render_ex(black, color, panel_w, panel_h, rotation, timestamp, week_start,
                       weather, NULL);
}

void calendar_render_ex(uint8_t *black, uint8_t *color, uint16_t panel_w, uint16_t panel_h,
                        uint8_t rotation, int32_t timestamp, uint8_t week_start,
                        const cal_weather_t *weather, const cal_page_opts_t *opts)
{
    if (!black || panel_w == 0 || panel_h == 0) {
        return;
    }
    Adafruit_GFX gfx;
    if (color) {
        GFX_begin_3c_ext(&gfx, panel_w, panel_h, black, color);
    } else {
        GFX_begin_ext(&gfx, panel_w, panel_h, black);
    }
    GFX_setRotation(&gfx, (GFX_Rotate)(rotation & 3));
    GFX_firstPage(&gfx);

    tm_t tm;
    transformTime((uint32_t)timestamp, &tm);

    /* The 4.2" 400x300 page is a pixel port of the J-Calendar reference
     * firmware (same fonts, same coordinates). Every other panel keeps the
     * adaptive layout below. */
    if (gfx._width == 400 && gfx._height == 300) {
        cal42_render(&gfx, timestamp, week_start & 1, weather, opts);
    } else {
        struct Lunar_Date lunar;
        LUNAR_SolarToLunar(&lunar, tm.tm_year + YEAR0, tm.tm_mon + 1, tm.tm_mday);
        draw_calendar_page(&gfx, gfx._width, gfx._height, &tm, &lunar, weather,
                           week_start & 1, color != NULL);
    }

    if (color) {
        invert_bytes(color, (size_t)panel_w * panel_h / 8);
    }
    GFX_end(&gfx);
}

void calendar_render_message(uint8_t *black, uint8_t *color, uint16_t panel_w, uint16_t panel_h,
                             uint8_t rotation, const char *line1, const char *line2,
                             const char *line3)
{
    if (!black || panel_w == 0 || panel_h == 0) {
        return;
    }
    Adafruit_GFX gfx;
    if (color) {
        GFX_begin_3c_ext(&gfx, panel_w, panel_h, black, color);
    } else {
        GFX_begin_ext(&gfx, panel_w, panel_h, black);
    }
    GFX_setRotation(&gfx, (GFX_Rotate)(rotation & 3));
    GFX_firstPage(&gfx);

    int16_t w = gfx._width, h = gfx._height;
    bool big = w >= 200;
    int16_t scale = w >= 300 ? 3 : 2;

    if (big) {
        if (line1) {
            draw_ascii_center(&gfx, w / 2, h * 34 / 100, line1, scale, GFX_RED);
        }
        if (line2) {
            draw_ascii_center(&gfx, w / 2, h * 50 / 100, line2, scale, GFX_BLACK);
        }
        if (line3) {
            draw_ascii_center(&gfx, w / 2, h * 66 / 100, line3, scale, GFX_BLACK);
        }
    } else {
        if (line1) {
            text_mid(&gfx, F_WQY9, 9, w / 2, h * 40 / 100, line1, GFX_RED, GFX_WHITE);
        }
        if (line2) {
            text_mid(&gfx, F_WQY9, 9, w / 2, h * 55 / 100, line2, GFX_BLACK, GFX_WHITE);
        }
        if (line3) {
            text_mid(&gfx, F_WQY9, 9, w / 2, h * 70 / 100, line3, GFX_BLACK, GFX_WHITE);
        }
    }

    if (color) {
        invert_bytes(color, (size_t)panel_w * panel_h / 8);
    }
    GFX_end(&gfx);
}
