/* Flash-stored slideshow: 8 slots of pre-rendered two-plane frames.
 *
 * Partition layout (944 KB):
 *   0x0000  header A (4 KB)   ping-pong pair: the valid header with the
 *   0x1000  header B (4 KB)   higher sequence number wins
 *   0x2000  slot i data at 0x2000 + i * 0xC000 (48 KB span, largest panel
 *           frame is the 4.37" at 47104 bytes)
 *
 * Write ordering keeps a power cut safe: frame data first, header last. A
 * partially written header fails its CRC and the previous one stays active.
 * The carousel progress lives in RTC slow memory, so no flash wear.
 */
#include "slideshow.h"

#include <string.h>

#include "app_core.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "slide";

#define SLIDE_HDR_MAGIC  0x534C4431u /* "SLD1" */
#define SLIDE_RTC_MAGIC  0x534C4450u /* "SLDP" */
#define HEADER_SECTOR    0x1000
#define HEADER_A_OFFSET  0x0000
#define HEADER_B_OFFSET  0x1000
#define SLOT_BASE_OFFSET 0x2000
#define SLOT_SPAN        0xC000 /* 48 KB, covers the 4.37" two-plane frame */

typedef struct {
    uint32_t magic;
    uint32_t seq;                          /* higher wins, bumped every commit */
    uint32_t slot_len[SLIDESHOW_SLOTS];    /* 0 = empty */
    uint32_t slot_crc[SLIDESHOW_SLOTS];    /* crc32 of the stored frame */
    uint32_t hdr_crc;                      /* crc32 of everything above */
} slide_hdr_t;

typedef struct {
    uint32_t magic;
    uint8_t current;
} slide_rtc_t;

RTC_DATA_ATTR static slide_rtc_t s_rtc;

static const esp_partition_t *s_part;
static slide_hdr_t s_hdr;
static uint8_t s_active_header; /* 0 = A, 1 = B */
static uint8_t s_current;      /* last shown slot, 0-based */

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static uint32_t slot_offset(uint8_t slot)
{
    return SLOT_BASE_OFFSET + (uint32_t)slot * SLOT_SPAN;
}

/* A slot has data at all (ignores whether it matches the current panel). */
static bool slot_stored(uint8_t slot)
{
    return s_hdr.slot_len[slot] != 0;
}

/* A slot can be shown on the current panel: stored and exactly two planes
 * of the current frame size. Frames uploaded before a panel change are
 * silently skipped by the carousel. */
static bool slot_playable(uint8_t slot)
{
    return s_hdr.slot_len[slot] != 0 &&
           s_hdr.slot_len[slot] == app_display_plane_bytes() * 2;
}

static bool read_header(uint32_t offset, slide_hdr_t *out)
{
    if (esp_partition_read(s_part, offset, out, sizeof(*out)) != ESP_OK) {
        return false;
    }
    if (out->magic != SLIDE_HDR_MAGIC) {
        return false;
    }
    return out->hdr_crc ==
           crc32_ieee((const uint8_t *)out, offsetof(slide_hdr_t, hdr_crc));
}

/* Write `next` into the inactive header sector, then make it active. */
static esp_err_t commit_header(slide_hdr_t *next)
{
    uint32_t target = s_active_header == 0 ? HEADER_B_OFFSET : HEADER_A_OFFSET;
    next->magic = SLIDE_HDR_MAGIC;
    next->seq = s_hdr.seq + 1;
    next->hdr_crc = crc32_ieee((const uint8_t *)next,
                               offsetof(slide_hdr_t, hdr_crc));

    esp_err_t err = esp_partition_erase_range(s_part, target, HEADER_SECTOR);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_partition_write(s_part, target, next, sizeof(*next));
    if (err != ESP_OK) {
        return err;
    }
    s_hdr = *next;
    s_active_header = (target == HEADER_A_OFFSET) ? 0 : 1;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

esp_err_t slideshow_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                      ESP_PARTITION_SUBTYPE_ANY, "slideshow");
    if (!s_part) {
        ESP_LOGW(TAG, "no slideshow partition; carousel disabled");
        return ESP_ERR_NOT_FOUND;
    }

    memset(&s_hdr, 0, sizeof(s_hdr));
    s_active_header = 0;
    slide_hdr_t a, b;
    bool va = read_header(HEADER_A_OFFSET, &a);
    bool vb = read_header(HEADER_B_OFFSET, &b);
    if (va && (!vb || a.seq >= b.seq)) {
        s_hdr = a;
        s_active_header = 0;
    } else if (vb) {
        s_hdr = b;
        s_active_header = 1;
    }

    if (s_rtc.magic == SLIDE_RTC_MAGIC) {
        s_current = s_rtc.current % SLIDESHOW_SLOTS;
    } else {
        s_rtc.magic = SLIDE_RTC_MAGIC;
        s_rtc.current = 0;
        s_current = 0;
    }

    uint8_t stored = 0, playable = 0;
    for (uint8_t i = 0; i < SLIDESHOW_SLOTS; i++) {
        if (slot_stored(i)) {
            stored++;
            if (slot_playable(i)) {
                playable++;
            }
        }
    }
    ESP_LOGI(TAG, "ready: %u slots stored, %u match the %u-byte frame",
             stored, playable, (unsigned)(app_display_plane_bytes() * 2));
    return ESP_OK;
}

bool slideshow_ready(void)
{
    return s_part != NULL;
}

esp_err_t slideshow_store_slot(uint8_t slot, const uint8_t *planes, size_t len)
{
    if (!s_part || slot >= SLIDESHOW_SLOTS || !planes) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len != app_display_plane_bytes() * 2) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint32_t offset = slot_offset(slot);
    size_t erase_len = (len + HEADER_SECTOR - 1) & ~(size_t)(HEADER_SECTOR - 1);
    TickType_t started = xTaskGetTickCount();

    esp_err_t err = esp_partition_erase_range(s_part, offset, erase_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slot %u erase: %s", slot + 1, esp_err_to_name(err));
        return err;
    }
    err = esp_partition_write(s_part, offset, planes, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slot %u write: %s", slot + 1, esp_err_to_name(err));
        return err;
    }

    slide_hdr_t next = s_hdr;
    next.slot_len[slot] = (uint32_t)len;
    next.slot_crc[slot] = crc32_ieee(planes, len);
    err = commit_header(&next);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slot %u header: %s", slot + 1, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "slot %u stored (%u bytes, %u ms)", slot + 1,
             (unsigned)len,
             (unsigned)(xTaskGetTickCount() - started) * portTICK_PERIOD_MS);
    return ESP_OK;
}

esp_err_t slideshow_clear_slot(uint8_t slot)
{
    if (!s_part || slot >= SLIDESHOW_SLOTS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!slot_stored(slot)) {
        return ESP_OK;
    }
    slide_hdr_t next = s_hdr;
    next.slot_len[slot] = 0;
    next.slot_crc[slot] = 0;
    esp_err_t err = commit_header(&next);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "slot %u cleared", slot + 1);
    return ESP_OK;
}

bool slideshow_show_next(void)
{
    if (!s_part) {
        return false;
    }
    for (int k = 1; k <= SLIDESHOW_SLOTS; k++) {
        uint8_t slot = (uint8_t)((s_current + k) % SLIDESHOW_SLOTS);
        if (!slot_playable(slot)) {
            continue;
        }
        if (!app_display_begin(s_hdr.slot_len[slot])) {
            /* Busy: a BLE/HTTP transfer or a refresh owns the display. Skip
             * this tick entirely instead of racing the owner. */
            return false;
        }
        uint8_t *buffer = app_display_buffer(NULL);
        if (!buffer) {
            app_display_abort();
            return false;
        }
        if (esp_partition_read(s_part, slot_offset(slot), buffer,
                               s_hdr.slot_len[slot]) != ESP_OK ||
            crc32_ieee(buffer, s_hdr.slot_len[slot]) != s_hdr.slot_crc[slot]) {
            app_display_abort();
            ESP_LOGW(TAG, "slot %u failed CRC, trying the next one", slot + 1);
            continue;
        }
        if (!app_display_set_received(s_hdr.slot_len[slot]) ||
            !app_display_submit()) {
            app_display_abort();
            return false;
        }
        app_display_set_user_content(true);
        s_current = slot;
        s_rtc.current = slot;
        ESP_LOGI(TAG, "carousel: showing slot %u", slot + 1);
        return true;
    }
    return false;
}

bool slideshow_active(void)
{
    if (!s_part || !app_config_get()->slideshow_enable) {
        return false;
    }
    for (uint8_t i = 0; i < SLIDESHOW_SLOTS; i++) {
        if (slot_stored(i)) {
            return true;
        }
    }
    return false;
}

uint8_t slideshow_current(void)
{
    return s_current;
}

void slideshow_restart(void)
{
    s_current = 0;
    s_rtc.current = 0;
}

void slideshow_set_current(uint8_t slot)
{
    if (slot < SLIDESHOW_SLOTS) {
        s_current = slot;
        s_rtc.current = slot;
    }
}

static void (*s_config_cb)(void);

void slideshow_set_config_cb(void (*cb)(void))
{
    s_config_cb = cb;
}

void slideshow_config_applied(void)
{
    if (s_config_cb) {
        s_config_cb();
    }
}

void slideshow_info_json(cJSON *root)
{
    if (!root) {
        return;
    }
    cJSON *ss = cJSON_AddObjectToObject(root, "slideshow");
    if (!ss) {
        return;
    }
    const app_config_t *cfg = app_config_get();
    cJSON_AddBoolToObject(ss, "enable", cfg->slideshow_enable != 0);
    cJSON_AddNumberToObject(ss, "interval", cfg->slideshow_interval_min);
    cJSON_AddBoolToObject(ss, "ready", s_part != NULL);
    cJSON *slots = cJSON_AddArrayToObject(ss, "slots");
    if (slots) {
        for (uint8_t i = 0; i < SLIDESHOW_SLOTS; i++) {
            cJSON_AddItemToArray(slots,
                                 cJSON_CreateBool(slot_stored(i)));
        }
    }
    cJSON_AddNumberToObject(ss, "current", s_current + 1);
}
