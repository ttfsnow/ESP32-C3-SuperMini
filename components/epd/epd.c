#include "epd.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "epd";

enum {
    CTRL_UC8176 = 0,
    CTRL_SSD1683,
    CTRL_UC8151,
    CTRL_SSD1680,
    CTRL_UC1675,
    CTRL_SSD1619,
};

/* SSD1680 full-refresh LUTs (standard waveforms). */
static const uint8_t LUT_213_BW[] = {
    0x22, 0x55, 0xAA, 0x55, 0xAA, 0x55, 0xAA, 0x11,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x1E, 0x1E, 0x1E, 0x1E, 0x1E, 0x1E, 0x1E, 0x1E,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t LUT_290_BW[] = {
    0x02, 0x02, 0x01, 0x11, 0x12, 0x12, 0x22, 0x22,
    0x66, 0x69, 0x69, 0x59, 0x58, 0x99, 0x99, 0x88,
    0x00, 0x00, 0x00, 0x00, 0xF8, 0xB4, 0x13, 0x51,
    0x35, 0x51, 0x51, 0x19, 0x01, 0x00,
};

static const epd_panel_info_t PANELS[] = {
    [EPD_PANEL_42_HANSOW_BWR] = {
        .id = EPD_PANEL_42_HANSOW_BWR,
        .name = "4.2\" Hanshow 400x300 BWR (UC8176)",
        .width = 400,
        .height = 300,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_UC8176,
        .panel_setting = 0x0F,
        .vcom_setting = 0x97,
        .needs_resolution = true,
    },
    [EPD_PANEL_42_SSD1683_BWR] = {
        .id = EPD_PANEL_42_SSD1683_BWR,
        .name = "4.2\" 400x300 BWR (SSD1683)",
        .width = 400,
        .height = 300,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_SSD1683,
        .needs_resolution = false,
    },
    [EPD_PANEL_213_BWR] = {
        .id = EPD_PANEL_213_BWR,
        .name = "2.13\" 104x212 BWR (UC8176)",
        .width = 104,
        .height = 212,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_UC8176,
        .panel_setting = 0x8F,
        .vcom_setting = 0x37,
        .needs_resolution = true,
    },
    [EPD_PANEL_266_BWR] = {
        .id = EPD_PANEL_266_BWR,
        .name = "2.66\" 152x296 BWR (UC8176)",
        .width = 152,
        .height = 296,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_UC8176,
        .panel_setting = 0x8F,
        .vcom_setting = 0x37,
        .needs_resolution = true,
    },
    [EPD_PANEL_213_BW] = {
        .id = EPD_PANEL_213_BW,
        .name = "2.13\" 128x250 BW (SSD1680)",
        .width = 128,
        .height = 250,
        .colors = 2,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_SSD1680,
        .lut = LUT_213_BW,
        .lut_len = sizeof(LUT_213_BW),
    },
    [EPD_PANEL_290_BW] = {
        .id = EPD_PANEL_290_BW,
        .name = "2.9\" 128x296 BW (SSD1680)",
        .width = 128,
        .height = 296,
        .colors = 2,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_SSD1680,
        .lut = LUT_290_BW,
        .lut_len = sizeof(LUT_290_BW),
    },
    [EPD_PANEL_437_BWR] = {
        .id = EPD_PANEL_437_BWR,
        .name = "4.37\" 368x512 BWR (UC8176, experimental)",
        .width = 368,
        .height = 512,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_UC8176,
        .panel_setting = 0x0F,
        .vcom_setting = 0x97,
        .needs_resolution = true,
    },
    [EPD_PANEL_213_BWR_250] = {
        .id = EPD_PANEL_213_BWR_250,
        .name = "2.13\" 128x250 BWR (UC8151/SE2213)",
        .width = 128,
        .height = 250,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 0,
        .controller = CTRL_UC8151,
        .panel_setting = 0x0F,
    },
    [EPD_PANEL_213_BWR_UC8151] = {
        .id = EPD_PANEL_213_BWR_UC8151,
        .name = "2.13\" 104x212 BWR (UC8151)",
        .width = 104,
        .height = 212,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 0,
        .controller = CTRL_UC8151,
        .panel_setting = 0x0F,
    },
    [EPD_PANEL_213_BWR_UC1675] = {
        .id = EPD_PANEL_213_BWR_UC1675,
        .name = "2.13\" 128x250 BWR (UC1675/SSD1675B)",
        .width = 128,
        .height = 250,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_UC1675,
        .needs_resolution = false,
    },
    /* Standard 4.2" BWR panel on SSD1619 (Waveshare 4.2inch e-Paper (B) V2
     * new revision, Good Display GDEY042Z98 family). Uses the SSD1683-style
     * command set; BUSY is HIGH while the controller is working. */
    [EPD_PANEL_42_SSD1619_BWR] = {
        .id = EPD_PANEL_42_SSD1619_BWR,
        .name = "4.2\" 400x300 BWR (SSD1619)",
        .width = 400,
        .height = 300,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 1,
        .controller = CTRL_SSD1619,
        .needs_resolution = false,
    },
    /* Standard 4.2" BWR panel on UC8176 / IL0398 (GDEW042Z15, Waveshare
     * 4.2inch e-Paper (B) V1). Unlike the Hanshow profile above, the generic
     * UC8176 panel pulls BUSY LOW while refreshing. */
    [EPD_PANEL_42_UC8176_BWR] = {
        .id = EPD_PANEL_42_UC8176_BWR,
        .name = "4.2\" 400x300 BWR (UC8176)",
        .width = 400,
        .height = 300,
        .colors = 3,
        .color_invert_default = false,
        .busy_level = 0,
        .controller = CTRL_UC8176,
        .panel_setting = 0x0F,
        .vcom_setting = 0x97,
        .needs_resolution = true,
    },
};

static epd_pins_t s_pins;
static const epd_panel_info_t *s_panel;
static spi_device_handle_t s_spi;
static bool s_bus_ready;
static bool s_ready;
#if CONFIG_PM_ENABLE
/* Hold while the panel controller is mid-operation: an automatic light sleep
 * during the charge-pump / BUSY phase glitches the control lines and leaves
 * some panels stuck with BUSY asserted (refresh timeout). */
static esp_pm_lock_handle_t s_pm_lock;
#endif

static void delay_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static esp_err_t spi_write(const uint8_t *data, size_t len)
{
    while (len > 0) {
        size_t chunk = len > 4096 ? 4096 : len;
        spi_transaction_t t = {
            .length = chunk * 8,
            .tx_buffer = data,
        };
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) {
            return err;
        }
        data += chunk;
        len -= chunk;
    }
    return ESP_OK;
}

static esp_err_t write_cmd(uint8_t cmd)
{
    gpio_set_level(s_pins.dc, 0);
    return spi_write(&cmd, 1);
}

static esp_err_t write_data(const uint8_t *data, size_t len)
{
    gpio_set_level(s_pins.dc, 1);
    return spi_write(data, len);
}

static esp_err_t write_cmd_data(uint8_t cmd, const uint8_t *data, size_t len)
{
    esp_err_t err = write_cmd(cmd);
    if (err != ESP_OK) {
        return err;
    }
    return write_data(data, len);
}

static esp_err_t write_plane(const uint8_t *data, size_t len, bool invert)
{
    if (!invert) {
        return write_data(data, len);
    }

    uint8_t tmp[512];
    while (len > 0) {
        size_t chunk = len > sizeof(tmp) ? sizeof(tmp) : len;
        for (size_t i = 0; i < chunk; i++) {
            tmp[i] = (uint8_t)(data[i] ^ 0xFF);
        }
        esp_err_t err = write_data(tmp, chunk);
        if (err != ESP_OK) {
            return err;
        }
        data += chunk;
        len -= chunk;
    }
    return ESP_OK;
}

static esp_err_t wait_idle(void)
{
#if CONFIG_PM_ENABLE
    bool locked = s_pm_lock && esp_pm_lock_acquire(s_pm_lock) == ESP_OK;
#endif
    int64_t deadline = esp_timer_get_time() + (int64_t)s_pins.busy_timeout_ms * 1000;
    while (gpio_get_level(s_pins.busy) == s_panel->busy_level) {
        if (esp_timer_get_time() > deadline) {
            ESP_LOGE(TAG, "BUSY timeout (level=%d)", gpio_get_level(s_pins.busy));
#if CONFIG_PM_ENABLE
            if (locked) {
                esp_pm_lock_release(s_pm_lock);
            }
#endif
            return ESP_ERR_TIMEOUT;
        }
        delay_ms(10);
    }
#if CONFIG_PM_ENABLE
    if (locked) {
        esp_pm_lock_release(s_pm_lock);
    }
#endif
    return ESP_OK;
}

static void hardware_reset(void)
{
    gpio_set_level(s_pins.rst, 1);
    delay_ms(200);
    gpio_set_level(s_pins.rst, 0);
    delay_ms(50);
    gpio_set_level(s_pins.rst, 1);
    delay_ms(200);
}

static esp_err_t set_window(void)
{
    uint8_t x[2] = {0x00, (uint8_t)((s_panel->width / 8) - 1)};
    uint8_t y[4] = {
        0x00,
        0x00,
        (uint8_t)((s_panel->height - 1) & 0xFF),
        (uint8_t)(((s_panel->height - 1) >> 8) & 0xFF),
    };
    uint8_t zero = 0x00;
    uint8_t y_counter[2] = {0x00, 0x00};
    esp_err_t err;

    err = write_cmd_data(0x44, x, sizeof(x));
    if (err == ESP_OK) err = write_cmd_data(0x45, y, sizeof(y));
    if (err == ESP_OK) err = write_cmd_data(0x4E, &zero, 1);
    if (err == ESP_OK) err = write_cmd_data(0x4F, y_counter, sizeof(y_counter));
    return err;
}

static esp_err_t controller_init_uc8176(void)
{
    static const uint8_t booster[] = {0x17, 0x17, 0x17};
    uint8_t resolution[4] = {
        (uint8_t)(s_panel->width >> 8),
        (uint8_t)(s_panel->width & 0xFF),
        (uint8_t)(s_panel->height >> 8),
        (uint8_t)(s_panel->height & 0xFF),
    };
    esp_err_t err;

    err = write_cmd_data(0x06, booster, sizeof(booster));
    if (err == ESP_OK) err = write_cmd(0x04);
    if (err == ESP_OK) err = wait_idle();
    if (err == ESP_OK) err = write_cmd_data(0x00, &s_panel->panel_setting, 1);
    if (err == ESP_OK && s_panel->needs_resolution) {
        err = write_cmd_data(0x61, resolution, sizeof(resolution));
    }
    if (err == ESP_OK) err = write_cmd_data(0x50, &s_panel->vcom_setting, 1);
    /* The original EPD213R/EPD420R drivers relied on the controller's default
     * full-screen window and did not send 0x11/0x44/0x45/0x4E/0x4F. Keep that
     * sequence for UC8176 compatibility. */
    if (err == ESP_OK) err = wait_idle();
    return err;
}

/* SSD1619 4.2" 400x300 BWR: same command set as SSD1683, with an explicit
 * driver output control (0x01) for the 300 gate lines. Busy is HIGH while
 * the controller is working (busy_level = 1). */
static esp_err_t controller_init_ssd1619(void)
{
    uint8_t driver[3] = {
        (uint8_t)((s_panel->height - 1) & 0xFF),
        (uint8_t)(((s_panel->height - 1) >> 8) & 0xFF),
        0x00,
    };
    static const uint8_t border[] = {0x05};
    static const uint8_t temp[] = {0x80};
    static const uint8_t entry[] = {0x03};
    /* SSD1619A reference sequence extras (dummy line, gate width, scan start
     * and display update control 1: normal RAM content for both planes). */
    static const uint8_t dummy[] = {0x2C};
    static const uint8_t gate_width[] = {0x0A};
    static const uint8_t scan_start[] = {0x00, 0x00};
    static const uint8_t update_ctl1[] = {0x00, 0x00};
    esp_err_t err;

    err = write_cmd(0x12); /* software reset */
    if (err == ESP_OK) err = wait_idle();
    if (err == ESP_OK) err = write_cmd_data(0x01, driver, sizeof(driver));
    if (err == ESP_OK) err = write_cmd_data(0x3A, dummy, sizeof(dummy));
    if (err == ESP_OK) err = write_cmd_data(0x3B, gate_width, sizeof(gate_width));
    if (err == ESP_OK) err = write_cmd_data(0x3C, border, sizeof(border));
    if (err == ESP_OK) err = write_cmd_data(0x21, update_ctl1, sizeof(update_ctl1));
    if (err == ESP_OK) err = write_cmd_data(0x0F, scan_start, sizeof(scan_start));
    if (err == ESP_OK) err = write_cmd_data(0x18, temp, sizeof(temp));
    if (err == ESP_OK) err = write_cmd_data(0x11, entry, sizeof(entry));
    if (err == ESP_OK) err = set_window();
    if (err == ESP_OK) err = wait_idle();
    return err;
}

static esp_err_t controller_init_ssd1683(void)
{
    static const uint8_t border[] = {0x05};
    static const uint8_t temp[] = {0x80};
    static const uint8_t entry[] = {0x03};
    esp_err_t err;

    err = write_cmd(0x12);
    if (err == ESP_OK) err = wait_idle();
    if (err == ESP_OK) err = write_cmd_data(0x3C, border, sizeof(border));
    if (err == ESP_OK) err = write_cmd_data(0x18, temp, sizeof(temp));
    if (err == ESP_OK) err = write_cmd_data(0x11, entry, sizeof(entry));
    if (err == ESP_OK) err = set_window();
    if (err == ESP_OK) err = wait_idle();
    return err;
}

static esp_err_t controller_init_uc8151(void)
{
    static const uint8_t vcom[] = {0x11, 0x07};
    static const uint8_t entry[] = {0x03};
    esp_err_t err;

    err = write_cmd_data(0x00, &s_panel->panel_setting, 1);
    if (err == ESP_OK) err = write_cmd_data(0x11, entry, sizeof(entry));
    if (err == ESP_OK) err = set_window();
    if (err == ESP_OK) err = write_cmd_data(0x50, vcom, sizeof(vcom));
    if (err == ESP_OK) err = write_cmd(0x04);
    if (err == ESP_OK) err = wait_idle();
    return err;
}

static esp_err_t controller_init_ssd1680(void)
{
    uint8_t driver[3] = {
        (uint8_t)((s_panel->height - 1) & 0xFF),
        (uint8_t)(((s_panel->height - 1) >> 8) & 0xFF),
        0x00,
    };
    static const uint8_t booster[] = {0xD7, 0xD6, 0x9D};
    static const uint8_t vcom[] = {0xA8};
    static const uint8_t dummy[] = {0x1A};
    static const uint8_t gate[] = {0x08};
    static const uint8_t entry[] = {0x03};
    esp_err_t err;

    err = write_cmd_data(0x01, driver, sizeof(driver));
    if (err == ESP_OK) err = write_cmd_data(0x0C, booster, sizeof(booster));
    if (err == ESP_OK) err = write_cmd_data(0x2C, vcom, sizeof(vcom));
    if (err == ESP_OK) err = write_cmd_data(0x3A, dummy, sizeof(dummy));
    if (err == ESP_OK) err = write_cmd_data(0x3B, gate, sizeof(gate));
    if (err == ESP_OK) err = write_cmd_data(0x11, entry, sizeof(entry));
    if (err == ESP_OK) err = write_cmd_data(0x32, s_panel->lut, s_panel->lut_len);
    if (err == ESP_OK) err = set_window();
    return err;
}

/* UC1675 / SSD1675B (JD79653) command set, sequence from the GDEY0213Z98
 * reference driver. Busy stays high while the controller is working. */
static esp_err_t controller_init_uc1675(void)
{
    uint8_t driver[3] = {
        (uint8_t)((s_panel->height - 1) & 0xFF),
        (uint8_t)(((s_panel->height - 1) >> 8) & 0xFF),
        0x00,
    };
    static const uint8_t entry[] = {0x03};
    static const uint8_t border[] = {0x05};
    static const uint8_t temp[] = {0x80};
    static const uint8_t update_ctl[] = {0x00, 0x80};
    static const uint8_t power_on[] = {0xF8};
    esp_err_t err;

    err = write_cmd(0x12); /* software reset */
    if (err == ESP_OK) err = wait_idle();
    if (err == ESP_OK) err = write_cmd_data(0x01, driver, sizeof(driver));
    if (err == ESP_OK) err = write_cmd_data(0x11, entry, sizeof(entry));
    if (err == ESP_OK) err = write_cmd_data(0x3C, border, sizeof(border));
    if (err == ESP_OK) err = write_cmd_data(0x18, temp, sizeof(temp));
    if (err == ESP_OK) err = write_cmd_data(0x21, update_ctl, sizeof(update_ctl));
    if (err == ESP_OK) err = set_window();
    if (err == ESP_OK) err = write_cmd_data(0x22, power_on, sizeof(power_on));
    if (err == ESP_OK) err = write_cmd(0x20);
    if (err == ESP_OK) err = wait_idle();
    return err;
}

const epd_panel_info_t *epd_panel_get(uint8_t panel_id)
{
    if (panel_id >= EPD_PANEL_COUNT) {
        return NULL;
    }
    return &PANELS[panel_id];
}

const epd_panel_info_t *epd_panel_current(void)
{
    return s_panel;
}

size_t epd_plane_bytes(const epd_panel_info_t *panel)
{
    if (!panel) {
        return 0;
    }
    return ((size_t)panel->width * panel->height) / 8;
}

esp_err_t epd_configure(const epd_pins_t *pins, uint8_t panel_id)
{
    const epd_panel_info_t *panel = epd_panel_get(panel_id);
    if (!pins || !panel) {
        return ESP_ERR_INVALID_ARG;
    }

#if CONFIG_PM_ENABLE
    if (!s_pm_lock) {
        esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "epd", &s_pm_lock);
    }
#endif

    s_pins = *pins;
    s_panel = panel;
    s_ready = false;

    if (!s_bus_ready) {
        spi_bus_config_t bus = {
            .mosi_io_num = pins->mosi,
            .miso_io_num = -1,
            .sclk_io_num = pins->sclk,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .max_transfer_sz = 4096,
        };
        esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
            return err;
        }

        spi_device_interface_config_t dev = {
            .clock_speed_hz = (int)pins->spi_hz,
            .mode = 0,
            .spics_io_num = pins->cs,
            .queue_size = 1,
        };
        err = spi_bus_add_device(SPI2_HOST, &dev, &s_spi);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "spi_bus_add_device: %s", esp_err_to_name(err));
            return err;
        }
        s_bus_ready = true;
    }

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << pins->dc) | (1ULL << pins->rst),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out_cfg);

    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << pins->busy),
        .mode = GPIO_MODE_INPUT,
        /* Bias the BUSY input towards "idle" so a marginal FPC contact that
         * lets the line float degrades into "no wait, send anyway" instead
         * of a 30 s hang: the panel completes its refresh on its own, only
         * the wait is skipped. */
        .pull_up_en = panel->busy_level == 0,
        .pull_down_en = panel->busy_level == 1,
    };
    gpio_config(&in_cfg);

    gpio_set_level(pins->dc, 0);
    gpio_set_level(pins->rst, 1);
    return ESP_OK;
}

esp_err_t epd_init(const epd_pins_t *pins, uint8_t panel_id)
{
    esp_err_t err = epd_configure(pins, panel_id);
    if (err != ESP_OK) {
        return err;
    }

    const epd_panel_info_t *panel = s_panel;
    hardware_reset();

    switch (panel->controller) {
    case CTRL_UC8176:
        err = controller_init_uc8176();
        break;
    case CTRL_SSD1683:
        err = controller_init_ssd1683();
        break;
    case CTRL_SSD1619:
        err = controller_init_ssd1619();
        break;
    case CTRL_UC1675:
        err = controller_init_uc1675();
        break;
    case CTRL_UC8151:
        err = controller_init_uc8151();
        break;
    case CTRL_SSD1680:
        err = controller_init_ssd1680();
        break;
    default:
        err = ESP_ERR_NOT_SUPPORTED;
        break;
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_ready = true;
    ESP_LOGI(TAG, "panel ready: %s (%ux%u, %u colours)",
             panel->name, panel->width, panel->height, panel->colors);
    return ESP_OK;
}

esp_err_t epd_display(const uint8_t *black, const uint8_t *color,
                      size_t plane_len, bool color_invert)
{
    if (!s_panel || !black || plane_len != epd_plane_bytes(s_panel)) {
        return ESP_ERR_INVALID_ARG;
    }

#if CONFIG_PM_ENABLE
    /* Counting lock: wait_idle() acquires it again for the charge-pump
     * phases. Keep it over the whole transfer so a light-sleep entry can
     * never glitch DC/CS/SCLK in the middle of the update. */
    bool pm_locked = s_pm_lock && esp_pm_lock_acquire(s_pm_lock) == ESP_OK;
#endif

    /* The first refresh after power application draws the biggest inrush
     * through the panel boost converter; with a marginal FPC contact the
     * controller wedges with BUSY asserted. A hardware reset releases it and
     * the second attempt succeeds, so retry once on timeout. */
    esp_err_t err = ESP_ERR_INVALID_STATE;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt > 0) {
            ESP_LOGW(TAG, "refresh timed out, resetting the panel and retrying");
            s_ready = false; /* epd_init() below issues a hardware reset */
        }

        if (!s_ready) {
            err = epd_init(&s_pins, s_panel->id);
            if (err != ESP_OK) {
                break;
            }
        }

        err = wait_idle();
        if (err != ESP_OK) {
            continue;
        }

        switch (s_panel->controller) {
        case CTRL_UC8176:
        case CTRL_UC8151:
            err = write_cmd(0x10);
            if (err == ESP_OK) err = write_plane(black, plane_len, false);
            if (err == ESP_OK && s_panel->colors == 3 && color) {
                err = write_cmd(0x13);
                if (err == ESP_OK) err = write_plane(color, plane_len, color_invert);
            }
            if (err == ESP_OK) err = write_cmd(0x12);
            break;

        case CTRL_SSD1683:
        case CTRL_SSD1619:
        case CTRL_UC1675: {
            static const uint8_t activate[] = {0xF7};
            err = write_cmd(0x24);
            if (err == ESP_OK) err = write_plane(black, plane_len, false);
            if (err == ESP_OK && s_panel->colors == 3 && color) {
                err = write_cmd(0x26);
                if (err == ESP_OK) err = write_plane(color, plane_len, color_invert);
            }
            if (err == ESP_OK) err = write_cmd_data(0x22, activate, sizeof(activate));
            if (err == ESP_OK) err = write_cmd(0x20);
            break;
        }

        case CTRL_SSD1680: {
            static const uint8_t activate[] = {0xC4};
            err = write_cmd(0x24);
            if (err == ESP_OK) err = write_plane(black, plane_len, false);
            if (err == ESP_OK) err = write_cmd_data(0x22, activate, sizeof(activate));
            if (err == ESP_OK) err = write_cmd(0x20);
            break;
        }

        default:
            err = ESP_ERR_NOT_SUPPORTED;
            break;
        }

        if (err == ESP_OK) {
            delay_ms(100);
            err = wait_idle();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "display refresh timeout");
            }
        } else if (err != ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGE(TAG, "display transfer failed: %s", esp_err_to_name(err));
        }

        if (err != ESP_ERR_TIMEOUT) {
            break;
        }
    }

#if CONFIG_PM_ENABLE
    if (pm_locked) {
        esp_pm_lock_release(s_pm_lock);
    }
#endif
    return err;
}

esp_err_t epd_sleep(void)
{
    if (!s_ready) {
        return ESP_OK;
    }

    esp_err_t err = ESP_OK;
    switch (s_panel->controller) {
    case CTRL_UC8176: {
        static const uint8_t sleep_code = 0xA5;
        err = write_cmd(0x02);
        if (err == ESP_OK) err = wait_idle();
        if (err == ESP_OK) err = write_cmd_data(0x07, &sleep_code, 1);
        break;
    }
    case CTRL_SSD1683: {
        static const uint8_t sleep_mode = 0x03;
        err = write_cmd_data(0x10, &sleep_mode, 1);
        break;
    }
    case CTRL_SSD1619: {
        static const uint8_t sleep_mode = 0x01; /* deep sleep mode 1 */
        err = write_cmd_data(0x10, &sleep_mode, 1);
        break;
    }
    case CTRL_UC8151: {
        static const uint8_t interval = 0xF7;
        static const uint8_t sleep_code = 0xA5;
        err = write_cmd_data(0x50, &interval, 1);
        if (err == ESP_OK) err = write_cmd(0x02);
        if (err == ESP_OK) err = wait_idle();
        if (err == ESP_OK) err = write_cmd_data(0x07, &sleep_code, 1);
        break;
    }
    case CTRL_SSD1680:
        err = write_cmd(0x10);
        break;
    case CTRL_UC1675: {
        static const uint8_t power_off[] = {0x83};
        static const uint8_t sleep_mode = 0x01;
        err = write_cmd_data(0x22, power_off, sizeof(power_off));
        if (err == ESP_OK) err = write_cmd(0x20);
        if (err == ESP_OK) err = wait_idle();
        if (err == ESP_OK) err = write_cmd_data(0x10, &sleep_mode, 1);
        break;
    }
    default:
        err = ESP_ERR_NOT_SUPPORTED;
        break;
    }

    s_ready = false;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sleep command failed: %s", esp_err_to_name(err));
    }
    return err;
}

bool epd_is_ready(void)
{
    return s_ready;
}
