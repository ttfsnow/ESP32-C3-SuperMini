#include "app_core.h"

#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "display";

static uint8_t *s_planes;
static size_t s_plane_len;
static size_t s_capacity;
static size_t s_expected;
static size_t s_received;
static bool s_locked;
static const epd_panel_info_t *s_panel;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_job;
static app_status_cb_t s_status_cb;
static void *s_status_arg;
static bool s_last_ok = true;
static char s_last_error[40];
static uint8_t s_hold_mask;

/* Screen-content ownership marker, kept in RTC no-init memory so it survives
 * deep sleep and resets while the board is powered. The magic guards against
 * garbage after a power cycle; power_manager resets it on cold boot / RST.
 * While set, the nightly 3:00 calendar refresh keeps the user's frame. */
#define CONTENT_MAGIC 0x55434F4Eu /* "UCON" */
typedef struct {
    uint32_t magic;
    uint8_t user_content;
} rtc_content_t;
RTC_NOINIT_ATTR static rtc_content_t s_content;

static void display_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (xSemaphoreTake(s_job, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        bool ok = false;
        esp_err_t err = ESP_ERR_INVALID_STATE;
        if (s_locked && s_planes && s_panel) {
            err = epd_display(s_planes, s_planes + s_plane_len, s_plane_len,
                              app_color_invert_effective());
            ok = (err == ESP_OK);
            if (ok) {
                ESP_LOGI(TAG, "frame refreshed");
                s_last_ok = true;
                s_last_error[0] = '\0';
                /* Keep the panel awake while a user/BLE session is active:
                 * waking a panel from deep sleep relies on the RST line and
                 * fails silently if that pulse is marginal, which left every
                 * later clear/test/image command "successful" without any
                 * visible update. */
                if (app_config_get()->auto_sleep && s_hold_mask == 0) {
                    epd_sleep();
                }
            } else {
                s_last_ok = false;
                snprintf(s_last_error, sizeof(s_last_error), "%s",
                         esp_err_to_name(err));
                ESP_LOGE(TAG, "frame refresh failed: %s", s_last_error);
            }
        }

        char status_json[192];
        size_t status_len = 0;
        if (s_status_cb) {
            snprintf(status_json, sizeof(status_json),
                     "{\"event\":\"display_done\",\"ok\":%s,\"error\":\"%s\"}",
                     ok ? "true" : "false", esp_err_to_name(err));
            status_len = 1;
        }

        /* Release the display buffer BEFORE notifying the upper layer so a
         * slow/blocked BLE notification can never leave the display busy. */
        s_locked = false;
        xSemaphoreGive(s_lock);

        if (status_len) {
            s_status_cb(status_json, s_status_arg);
        }
    }
}

esp_err_t app_display_init(void)
{
    const app_config_t *cfg = app_config_get();
    s_panel = epd_panel_get(cfg->panel_id);
    if (!s_panel) {
        s_panel = epd_panel_get(EPD_PANEL_42_HANSOW_BWR);
    }
    if (!s_panel) {
        return ESP_ERR_NOT_FOUND;
    }

    s_plane_len = epd_plane_bytes(s_panel);
    s_capacity = s_plane_len * 2;
    s_planes = heap_caps_malloc(s_capacity, MALLOC_CAP_8BIT);
    if (!s_planes) {
        ESP_LOGE(TAG, "not enough memory for %u byte frame buffer", (unsigned)s_capacity);
        return ESP_ERR_NO_MEM;
    }
    memset(s_planes, 0x00, s_capacity);

    /* Binary semaphore used as an ownership token for the staging buffer.
     * It is intentionally not a mutex because the HTTP task takes it and the
     * display task releases it; releasing a FreeRTOS mutex from a non-owner
     * task is undefined behaviour. */
    s_lock = xSemaphoreCreateBinary();
    s_job = xSemaphoreCreateBinary();
    if (!s_lock || !s_job) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_lock);

    BaseType_t rc = xTaskCreate(display_task, "epd_display", 6144, NULL, 5, NULL);
    if (rc != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    epd_pins_t pins = {
        .sclk = CONFIG_EPD_SPI_SCLK,
        .mosi = CONFIG_EPD_SPI_MOSI,
        .cs = CONFIG_EPD_SPI_CS,
        .dc = CONFIG_EPD_DC,
        .rst = CONFIG_EPD_RST,
        .busy = CONFIG_EPD_BUSY,
        .spi_hz = CONFIG_EPD_SPI_HZ,
        .busy_timeout_ms = CONFIG_EPD_BUSY_TIMEOUT_MS,
    };
    esp_err_t err = epd_configure(&pins, s_panel->id);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SPI/GPIO configure failed: %s", esp_err_to_name(err));
    }

    /* The panel is initialised lazily on the first frame. This keeps boot fast
     * even if the panel is missing or the selected profile is wrong, and makes
     * sure SPI access only ever happens from the display task. */
    ESP_LOGI(TAG, "staging buffer: %u bytes (2 x %u), panel will init on first frame",
             (unsigned)s_capacity, (unsigned)s_plane_len);
    return ESP_OK;
}

bool app_display_begin(size_t expected_len)
{
    if (!s_planes || (expected_len != s_plane_len && expected_len != s_capacity)) {
        return false;
    }
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return false;
    }
    s_locked = true;
    s_expected = expected_len;
    s_received = 0;
    return true;
}

uint8_t *app_display_buffer(size_t *capacity)
{
    if (!s_planes) {
        return NULL;
    }
    if (capacity) {
        *capacity = s_capacity;
    }
    return s_planes;
}

bool app_display_write(size_t offset, const uint8_t *data, size_t len)
{
    if (!s_locked || !data || offset != s_received ||
        offset + len > s_expected || offset + len > s_capacity) {
        return false;
    }
    memcpy(s_planes + offset, data, len);
    s_received += len;
    return true;
}

bool app_display_set_received(size_t bytes)
{
    if (!s_locked || bytes > s_expected || bytes > s_capacity) {
        return false;
    }
    s_received = bytes;
    return true;
}

bool app_display_submit(void)
{
    if (!s_locked || s_received != s_expected) {
        return false;
    }
    if (s_expected == s_plane_len) {
        memset(s_planes + s_plane_len, 0x00, s_plane_len);
    }
    if (xSemaphoreGive(s_job) != pdTRUE) {
        return false;
    }
    return true;
}

void app_display_abort(void)
{
    if (s_locked) {
        s_locked = false;
        xSemaphoreGive(s_lock);
    }
}

bool app_display_clear(void)
{
    if (!app_display_begin(s_capacity)) {
        return false;
    }
    memset(s_planes, 0xFF, s_plane_len);
    memset(s_planes + s_plane_len, 0x00, s_plane_len);
    app_display_set_received(s_capacity);
    if (!app_display_submit()) {
        app_display_abort();
        return false;
    }
    app_display_set_user_content(true);
    return true;
}

bool app_display_test_pattern(void)
{
    if (!app_display_begin(s_capacity)) {
        return false;
    }

    /* Three vertical bars: black / white / red (red becomes black on BW). */
    const uint16_t width = s_panel->width;
    const uint16_t height = s_panel->height;
    const size_t row_bytes = width / 8;
    memset(s_planes, 0xFF, s_plane_len);
    memset(s_planes + s_plane_len, 0x00, s_plane_len);

    uint16_t third = width / 3;
    for (uint16_t y = 0; y < height; y++) {
        for (uint16_t x = 0; x < width; x++) {
            size_t byte = (size_t)y * row_bytes + (x >> 3);
            uint8_t bit = (uint8_t)(0x80u >> (x & 7));
            if (x < third) {
                s_planes[byte] &= (uint8_t)~bit;
            } else if (x >= width - third) {
                s_planes[byte] &= (uint8_t)~bit;
                if (s_panel->colors == 3) {
                    s_planes[s_plane_len + byte] |= bit;
                }
            }
        }
    }

    app_display_set_received(s_capacity);
    if (!app_display_submit()) {
        app_display_abort();
        return false;
    }
    app_display_set_user_content(true);
    return true;
}

bool app_display_sleep(void)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    bool was_locked = s_locked;
    if (!was_locked) {
        s_locked = true;
        epd_sleep();
        s_locked = false;
    }
    xSemaphoreGive(s_lock);
    return !was_locked;
}

bool app_display_busy(void)
{
    /* s_locked is held from begin() until the panel update (and its sleep
     * command) have finished in the display task, so it also covers the
     * asynchronous refresh: callers will not enter deep sleep mid-refresh. */
    return s_locked || !s_planes;
}

void app_display_set_user_content(bool user)
{
    s_content.magic = CONTENT_MAGIC;
    s_content.user_content = user ? 1 : 0;
}

void app_display_reset_user_content(void)
{
    s_content.magic = 0;
    s_content.user_content = 0;
}

bool app_display_user_content(void)
{
    return s_content.magic == CONTENT_MAGIC && s_content.user_content != 0;
}

void app_display_set_hold(uint8_t source, bool hold)
{
    if (!source) {
        return;
    }
    uint8_t prev = s_hold_mask;
    s_hold_mask = hold ? (uint8_t)(s_hold_mask | source)
                       : (uint8_t)(s_hold_mask & ~source);
    if (prev != 0 && s_hold_mask == 0 &&
        app_config_get()->auto_sleep &&
        xSemaphoreTake(s_lock, 0) == pdTRUE) {
        if (!s_locked) {
            s_locked = true;
            epd_sleep();
            s_locked = false;
        }
        xSemaphoreGive(s_lock);
    }
}

bool app_display_panel_held(void)
{
    return s_hold_mask != 0;
}

size_t app_display_plane_bytes(void)
{
    return s_plane_len;
}

uint16_t app_display_width(void)
{
    return s_panel ? s_panel->width : 0;
}

uint16_t app_display_height(void)
{
    return s_panel ? s_panel->height : 0;
}

uint8_t app_display_colors(void)
{
    return s_panel ? s_panel->colors : 0;
}

const epd_panel_info_t *app_display_panel(void)
{
    return s_panel;
}

cJSON *app_display_info_json(void)
{
    if (!s_panel) {
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    cJSON_AddNumberToObject(root, "id", s_panel->id);
    cJSON_AddStringToObject(root, "name", s_panel->name);
    cJSON_AddNumberToObject(root, "width", s_panel->width);
    cJSON_AddNumberToObject(root, "height", s_panel->height);
    cJSON_AddNumberToObject(root, "colors", s_panel->colors);
    cJSON_AddNumberToObject(root, "plane_bytes", s_plane_len);
    cJSON_AddBoolToObject(root, "color_invert", app_color_invert_effective());
    cJSON_AddBoolToObject(root, "busy", app_display_busy());
    cJSON_AddBoolToObject(root, "last_ok", s_last_ok);
    cJSON_AddStringToObject(root, "last_error", s_last_error);
    return root;
}

void app_display_set_status_cb(app_status_cb_t cb, void *arg)
{
    s_status_cb = cb;
    s_status_arg = arg;
}
