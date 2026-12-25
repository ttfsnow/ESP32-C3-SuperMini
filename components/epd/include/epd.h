#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Panel ids are also exposed through the HTTP / BLE config API. Do not reorder. */
typedef enum {
    EPD_PANEL_42_HANSOW_BWR = 0, /* 4.2" 400x300 BWR, UC8176 compatible */
    EPD_PANEL_42_SSD1683_BWR = 1, /* 4.2" 400x300 BWR, SSD1683 compatible */
    EPD_PANEL_213_BWR = 2,       /* 2.13" 104x212 BWR, UC8176 */
    EPD_PANEL_266_BWR = 3,       /* 2.66" 152x296 BWR, UC8176 */
    EPD_PANEL_213_BW = 4,        /* 2.13" 128x250 BW, SSD1680 */
    EPD_PANEL_290_BW = 5,        /* 2.9" 128x296 BW, SSD1680 */
    EPD_PANEL_437_BWR = 6,       /* 4.37" 368x512 BWR, experimental */
    EPD_PANEL_213_BWR_250 = 7,   /* 2.13" 128x250 BWR, UC8151 / SE2213 */
    EPD_PANEL_213_BWR_UC8151 = 8, /* 2.13" 104x212 BWR, UC8151 */
    EPD_PANEL_213_BWR_UC1675 = 9, /* 2.13" 128x250 BWR, UC1675 / SSD1675B */
    EPD_PANEL_42_SSD1619_BWR = 10, /* 4.2" 400x300 BWR, SSD1619 */
    EPD_PANEL_42_UC8176_BWR = 11, /* 4.2" 400x300 BWR, UC8176 (GDEW042Z15) */
    EPD_PANEL_COUNT
} epd_panel_id_t;

typedef struct {
    uint8_t id;
    const char *name;
    uint16_t width;
    uint16_t height;
    uint8_t colors;              /* 2 = BW, 3 = BWR */
    bool color_invert_default;   /* canonical color plane -> controller polarity */
    uint8_t busy_level;
    uint8_t controller;
    uint8_t panel_setting;
    uint8_t vcom_setting;
    bool needs_resolution;
    const uint8_t *lut;
    uint16_t lut_len;
} epd_panel_info_t;

typedef struct {
    int sclk;
    int mosi;
    int cs;
    int dc;
    int rst;
    int busy;
    uint32_t spi_hz;
    uint32_t busy_timeout_ms;
} epd_pins_t;

/* Get a static panel description. Returns NULL for an invalid id. */
const epd_panel_info_t *epd_panel_get(uint8_t panel_id);
const epd_panel_info_t *epd_panel_current(void);

size_t epd_plane_bytes(const epd_panel_info_t *panel);

/* Store the pin/panel configuration and initialise SPI/GPIO only.
 * The controller itself is initialised by epd_init() on the first frame. */
esp_err_t epd_configure(const epd_pins_t *pins, uint8_t panel_id);

/* Initialise SPI/GPIO and the panel controller. Safe to call again after sleep. */
esp_err_t epd_init(const epd_pins_t *pins, uint8_t panel_id);

/*
 * Send a complete frame. Both planes use the host-neutral format:
 *   black plane: bit=1 white, bit=0 black
 *   color plane: bit=1 red/colour, bit=0 no colour
 * `color_invert` selects the controller colour-plane polarity. It is usually
 * taken from epd_panel_info_t::color_invert_default.
 */
esp_err_t epd_display(const uint8_t *black, const uint8_t *color,
                      size_t plane_len, bool color_invert);

esp_err_t epd_sleep(void);
bool epd_is_ready(void);

#ifdef __cplusplus
}
#endif
