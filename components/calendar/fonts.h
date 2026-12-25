#ifndef __FONTS_H
#define __FONTS_H

#include "u8g2_font.h"

/* Compact subsets used by the small panels (9/12 px lunar glyphs, digits). */
extern const uint8_t u8g2_font_wqy9_t_lunar[] U8G2_FONT_SECTION("u8g2_font_wqy9_t_lunar");
extern const uint8_t u8g2_font_wqy12_t_lunar[] U8G2_FONT_SECTION("u8g2_font_wqy12_t_lunar");

extern const uint8_t u8g2_font_helvB14_tn[] U8G2_FONT_SECTION("u8g2_font_helvB14_tn");
extern const uint8_t u8g2_font_helvB18_tn[] U8G2_FONT_SECTION("u8g2_font_helvB18_tn");

/* ------------------------------------------------------------------ */
/* Fonts taken verbatim from u8g2, the same set the J-Calendar         */
/* reference firmware draws with, so the 4.2" page is pixel compatible.*/
/* ------------------------------------------------------------------ */

/* Bold digit faces: 25 px for the year/month/day header, 17 px for the */
/* date numbers, 14 px for the countdown digits.                        */
extern const uint8_t u8g2_font_fub25_tn[] U8G2_FONT_SECTION("u8g2_font_fub25_tn");
extern const uint8_t u8g2_font_fub17_tn[] U8G2_FONT_SECTION("u8g2_font_fub17_tn");
extern const uint8_t u8g2_font_fub14_tn[] U8G2_FONT_SECTION("u8g2_font_fub14_tn");

/* WenQuanYi bitmap song, full GB2312 (weather text / course names are   */
/* arbitrary user data, so the complete range is required).             */
extern const uint8_t u8g2_font_wqy16_t_gb2312[] U8G2_FONT_SECTION("u8g2_font_wqy16_t_gb2312");
extern const uint8_t u8g2_font_wqy12_t_gb2312[] U8G2_FONT_SECTION("u8g2_font_wqy12_t_gb2312");

/* Digits + degree sign used for "12 - 21°C". */
extern const uint8_t u8g2_font_tenthinnerguys_tf[] U8G2_FONT_SECTION("u8g2_font_tenthinnerguys_tf");

/* QWeather icon set (U+F101 .. U+F146), copied from the reference project. */
extern const uint8_t u8g2_font_qweather_icon_16[] U8G2_FONT_SECTION("u8g2_font_qweather_icon_16");

#endif
