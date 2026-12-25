#include "ble_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_core.h"
#include "calendar_service.h"
#include "esp_bt.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "slideshow.h"
#include "wifi_portal.h"

static const char *TAG = "ble";

#define PROTO_MAGIC0 0x45
#define PROTO_MAGIC1 0x50
#define PROTO_VERSION 1

#define CMD_PING 0x01
#define CMD_INFO 0x02
#define CMD_CONFIG 0x03
#define CMD_CLEAR 0x04
#define CMD_SLEEP 0x05
#define CMD_REBOOT 0x06
#define CMD_GET_CONFIG 0x07
#define CMD_TEST_PATTERN 0x08
#define CMD_CALENDAR 0x09
#define CMD_IMG_BEGIN 0x10
#define CMD_IMG_CHUNK 0x11
#define CMD_IMG_END 0x12
#define CMD_IMG_ABORT 0x13

#define FRAME_HEADER_LEN 8
/* CONFIG frames carry the study schedule (up to 800 bytes) plus keys, so the
 * old 600-byte frame limit silently rejected schedule/long-settings saves. */
#define MAX_FRAME_PAYLOAD 1200

/* Standard Nordic UART Service (NUS) UUIDs. */
static const ble_uuid128_t s_svc_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);
static const ble_uuid128_t s_rx_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);
static const ble_uuid128_t s_tx_uuid =
    BLE_UUID128_INIT(0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
                     0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

static uint16_t s_rx_handle;
static uint16_t s_tx_handle;
static uint8_t s_rx_buf[MAX_FRAME_PAYLOAD];
static size_t s_rx_len;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static bool s_adv_active;
static bool s_started;
static uint16_t s_adv_itvl = 1600; /* 0.625 ms units = 1 s */
static uint32_t s_adv_retry_ms = 500;
static char s_name[40];

static void start_advertising(void);
static int ble_link_gap_event(struct ble_gap_event *event, void *arg);

static bool s_img_active;
static uint32_t s_img_total;
static uint32_t s_img_received;
static uint32_t s_img_last_ack;
static uint32_t s_img_crc;
/* Carousel target from IMG_BEGIN: 0 = show now (legacy path),
 * 1..SLIDESHOW_SLOTS = store into that flash slot. */
static uint8_t s_img_slot;
static bool s_img_show_after;

static struct ble_npl_event s_status_ev;
static struct ble_npl_callout s_adv_callout;
static char s_status_json[256];

static uint16_t crc16_ccitt(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                 : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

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

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void notify_chunk(uint8_t msg_id, uint8_t seq, uint8_t flags,
                         const uint8_t *data, size_t len)
{
    uint8_t buffer[600];
    if (len + 4 > sizeof(buffer)) {
        return;
    }
    buffer[0] = 0xF1; /* fragmented notification */
    buffer[1] = msg_id;
    buffer[2] = seq;
    buffer[3] = flags;
    memcpy(buffer + 4, data, len);

    struct os_mbuf *om = ble_hs_mbuf_from_flat(buffer, len + 4);
    if (!om) {
        ESP_LOGW(TAG, "notify alloc failed");
        return;
    }
    int rc = ble_gatts_notify_custom(s_conn_handle, s_tx_handle, om);
    if (rc != 0) {
        ESP_LOGW(TAG, "notify rc=%d", rc);
    }
}

static void notify_text(const char *text)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_tx_handle == 0) {
        return;
    }
    size_t len = strlen(text);
    size_t mtu = ble_att_mtu(s_conn_handle);
    if (mtu < 23) {
        mtu = 23;
    }
    size_t max_payload = mtu - 3;
    if (max_payload > 512) {
        /* Web Bluetooth implementations commonly cap characteristic values
         * at 512 bytes even when the negotiated ATT MTU is larger. */
        max_payload = 512;
    }
    if (len <= max_payload) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(text, len);
        if (!om) {
            ESP_LOGW(TAG, "notify alloc failed");
            return;
        }
        int rc = ble_gatts_notify_custom(s_conn_handle, s_tx_handle, om);
        if (rc != 0) {
            ESP_LOGW(TAG, "notify rc=%d", rc);
        }
        return;
    }

    /* Split large JSON into 0xF1-tagged fragments. The browser reassembles
     * them before decoding UTF-8, so multi-byte characters stay intact. */
    size_t max_data = max_payload > 12 ? max_payload - 4 : 8;
    if (max_data > 596) {
        max_data = 596;
    }
    static uint8_t s_msg_id;
    uint8_t msg_id = s_msg_id++;
    uint8_t seq = 0;
    size_t offset = 0;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > max_data) {
            chunk = max_data;
        }
        uint8_t flags = (offset == 0 ? 0x01 : 0x00) |
                        (offset + chunk >= len ? 0x02 : 0x00);
        notify_chunk(msg_id, seq, flags, (const uint8_t *)text + offset, chunk);
        offset += chunk;
        seq++;
    }
}

static void status_ev_cb(struct ble_npl_event *ev)
{
    (void)ev;
    notify_text(s_status_json);
}

static void adv_restart_cb(struct ble_npl_event *ev)
{
    (void)ev;
    start_advertising();
}

static void schedule_adv_restart(void)
{
    struct ble_npl_eventq *evq = nimble_port_get_dflt_eventq();
    if (evq) {
        ble_npl_callout_reset(&s_adv_callout,
                              ble_npl_time_ms_to_ticks32(s_adv_retry_ms));
    }
}

void ble_link_post_status(const char *json, void *arg)
{
    (void)arg;
    if (!json || !s_started) {
        return;
    }
    snprintf(s_status_json, sizeof(s_status_json), "%s", json);
    if (nimble_port_get_dflt_eventq()) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_status_ev);
    }
}

static void send_error(const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", message);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text) {
        notify_text(text);
        free(text);
    }
}

static cJSON *build_info(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "device_id", app_device_id());
    cJSON_AddStringToObject(root, "device_name", app_device_name());
    cJSON_AddStringToObject(root, "version", APP_VERSION);
    cJSON_AddStringToObject(root, "transport", "ble");
    cJSON_AddNumberToObject(root, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "mtu",
                            s_conn_handle == BLE_HS_CONN_HANDLE_NONE
                                ? 23 : ble_att_mtu(s_conn_handle));
    cJSON *panel = app_display_info_json();
    if (panel) {
        cJSON_AddItemToObject(root, "panel", panel);
    }
    cJSON *config = app_config_to_json();
    if (config) {
        cJSON_AddItemToObject(root, "config", config);
    }
    /* Wi-Fi state (STA link, last disconnect reason, scan results). */
    wifi_portal_info_json(root);
    calendar_service_info_json(root);
    slideshow_info_json(root);
    return root;
}

static void send_json(cJSON *root)
{
    if (!root) return;
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text) {
        notify_text(text);
        free(text);
    }
}

static void handle_config(const uint8_t *payload, uint16_t len)
{
    /* .bss rather than the NimBLE host task stack: a 1.2 KB local plus cJSON
     * parsing was a large part of the 6 KB stack budget. */
    static char json[MAX_FRAME_PAYLOAD + 1];
    size_t copy = len < sizeof(json) - 1 ? len : sizeof(json) - 1;
    memcpy(json, payload, copy);
    json[copy] = '\0';

    cJSON *root = cJSON_Parse(json);
    if (!root) {
        send_error("bad json");
        return;
    }
    bool reboot = false;
    esp_err_t err = app_config_apply_json(root, &reboot);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        send_error("save failed");
        return;
    }
    wifi_portal_apply_config();
    calendar_service_config_changed();
    /* Re-evaluate the carousel timer right away (power manager task). */
    slideshow_config_applied();

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "reboot_required", reboot);
    cJSON *config = app_config_to_json();
    if (config) {
        cJSON_AddItemToObject(resp, "config", config);
    }
    send_json(resp);
}

static void handle_img_begin(const uint8_t *payload, uint16_t len)
{
    if (len < 14) {
        send_error("bad image header");
        return;
    }
    uint16_t width = read_le16(payload + 0);
    uint16_t height = read_le16(payload + 2);
    uint8_t flags = payload[4];
    uint8_t slot = payload[5]; /* wire slot: 0 = show, 1..8 = store */
    uint32_t total = read_le32(payload + 6);
    uint32_t crc = read_le32(payload + 10);

    if (width != app_display_width() || height != app_display_height()) {
        send_error("panel size mismatch");
        return;
    }
    if (total != app_display_plane_bytes() && total != app_display_plane_bytes() * 2) {
        send_error("bad image length");
        return;
    }
    if (slot > SLIDESHOW_SLOTS) {
        send_error("bad slot");
        return;
    }
    if (slot > 0 && total != app_display_plane_bytes() * 2) {
        send_error("slot needs both planes");
        return;
    }
    if (s_img_active) {
        /* A previous transfer never finished (e.g. link stalled mid-upload):
         * reclaim the staging buffer instead of reporting a permanent busy. */
        app_display_abort();
        s_img_active = false;
    }
    if (!app_display_begin(total)) {
        send_error("display busy");
        return;
    }

    s_img_active = true;
    s_img_total = total;
    s_img_received = 0;
    s_img_last_ack = 0;
    s_img_crc = crc;
    s_img_slot = slot;
    s_img_show_after = (flags & 0x02) != 0; /* store, then refresh the panel */

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "total", total);
    cJSON_AddNumberToObject(resp, "mtu", ble_att_mtu(s_conn_handle));
    send_json(resp);
}

static void handle_img_chunk(const uint8_t *payload, uint16_t len)
{
    if (!s_img_active || len < 5) {
        send_error("no image transfer");
        return;
    }
    uint32_t offset = read_le32(payload);
    size_t data_len = len - 4;
    if (!app_display_write(offset, payload + 4, data_len)) {
        /* Drop the broken transfer so the display lock is not held forever. */
        app_display_abort();
        s_img_active = false;
        send_error("offset mismatch");
        return;
    }
    s_img_received = offset + (uint32_t)data_len;

    if (s_img_received >= s_img_total ||
        s_img_received - s_img_last_ack >= 4096) {
        s_img_last_ack = s_img_received;
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddNumberToObject(resp, "ack", s_img_received);
        send_json(resp);
    }
}

static void handle_img_end(void)
{
    if (!s_img_active || s_img_received != s_img_total) {
        app_display_abort();
        s_img_active = false;
        send_error("incomplete image");
        return;
    }
    size_t capacity = 0;
    uint8_t *buffer = app_display_buffer(&capacity);
    uint32_t actual = buffer ? crc32_ieee(buffer, s_img_total) : 0;
    if (!buffer || actual != s_img_crc) {
        app_display_abort();
        s_img_active = false;
        send_error("crc mismatch");
        return;
    }
    if (s_img_slot > 0) {
        /* Carousel upload: persist the frame in its flash slot first. The
         * flash erase/write runs here (a few hundred ms); the ATT reply can
         * lag behind without breaking the link. */
        esp_err_t err = slideshow_store_slot(s_img_slot - 1, buffer, s_img_total);
        if (err != ESP_OK) {
            app_display_abort();
            s_img_active = false;
            send_error("slot write failed");
            return;
        }
        if (!s_img_show_after) {
            app_display_abort(); /* release the staging buffer, no refresh */
            s_img_active = false;
            cJSON *resp = cJSON_CreateObject();
            cJSON_AddBoolToObject(resp, "ok", true);
            cJSON_AddNumberToObject(resp, "slot", s_img_slot);
            cJSON_AddBoolToObject(resp, "stored", true);
            send_json(resp);
            return;
        }
        /* The preview puts this slot on screen: the carousel resumes after
         * it instead of showing it again. */
        slideshow_set_current((uint8_t)(s_img_slot - 1));
        /* fall through: submit() refreshes the stored frame as a preview */
    }
    if (!app_display_submit()) {
        app_display_abort();
        s_img_active = false;
        send_error("submit failed");
        return;
    }
    s_img_active = false;
    /* User-uploaded frame: suppress the nightly 3:00 calendar refresh. */
    app_display_set_user_content(true);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "queued", true);
    if (s_img_slot > 0) {
        cJSON_AddNumberToObject(resp, "slot", s_img_slot);
        cJSON_AddBoolToObject(resp, "stored", true);
    }
    send_json(resp);
}

static void process_frame(const uint8_t *frame, uint16_t frame_len)
{
    if (frame_len < FRAME_HEADER_LEN) {
        send_error("short frame");
        return;
    }
    if (frame[0] != PROTO_MAGIC0 || frame[1] != PROTO_MAGIC1 ||
        frame[2] != PROTO_VERSION) {
        send_error("bad magic");
        return;
    }
    uint8_t cmd = frame[3];
    uint16_t payload_len = read_le16(frame + 4);
    if ((uint32_t)payload_len + FRAME_HEADER_LEN > frame_len) {
        send_error("length overflow");
        return;
    }
    const uint8_t *payload = frame + FRAME_HEADER_LEN;
    uint16_t crc = read_le16(frame + 6);
    if (crc16_ccitt(payload, payload_len) != crc) {
        send_error("frame crc");
        return;
    }

    switch (cmd) {
    case CMD_PING: {
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddStringToObject(resp, "event", "pong");
        cJSON_AddNumberToObject(resp, "mtu", ble_att_mtu(s_conn_handle));
        send_json(resp);
        break;
    }
    case CMD_INFO:
        send_json(build_info());
        break;
    case CMD_CONFIG:
        handle_config(payload, payload_len);
        break;
    case CMD_CLEAR: {
        if (s_img_active) {
            app_display_abort();
            s_img_active = false;
        }
        bool ok = app_display_clear();
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", ok);
        cJSON_AddStringToObject(resp, "action", "clear");
        if (!ok) {
            cJSON_AddStringToObject(resp, "error", "display busy");
        }
        send_json(resp);
        break;
    }
    case CMD_SLEEP: {
        bool ok = app_display_sleep();
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", ok);
        cJSON_AddStringToObject(resp, "action", "sleep");
        if (!ok) {
            cJSON_AddStringToObject(resp, "error", "display busy");
        }
        send_json(resp);
        break;
    }
    case CMD_REBOOT: {
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddStringToObject(resp, "event", "reboot");
        send_json(resp);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
        break;
    }
    case CMD_GET_CONFIG:
        send_json(app_config_to_json());
        break;
    case CMD_TEST_PATTERN: {
        if (s_img_active) {
            app_display_abort();
            s_img_active = false;
        }
        bool ok = app_display_test_pattern();
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", ok);
        cJSON_AddStringToObject(resp, "action", "test_pattern");
        if (!ok) {
            cJSON_AddStringToObject(resp, "error", "display busy");
        }
        send_json(resp);
        break;
    }
    case CMD_CALENDAR: {
        if (s_img_active) {
            app_display_abort();
            s_img_active = false;
        }
        calendar_service_refresh();
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddStringToObject(resp, "event", "calendar_queued");
        send_json(resp);
        break;
    }
    case CMD_IMG_BEGIN:
        handle_img_begin(payload, payload_len);
        break;
    case CMD_IMG_CHUNK:
        handle_img_chunk(payload, payload_len);
        break;
    case CMD_IMG_END:
        handle_img_end();
        break;
    case CMD_IMG_ABORT: {
        app_display_abort();
        s_img_active = false;
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddStringToObject(resp, "event", "image_aborted");
        send_json(resp);
        break;
    }
    default:
        send_error("unknown command");
        break;
    }
}

static void rx_feed(const uint8_t *data, size_t len)
{
    if (s_rx_len + len > sizeof(s_rx_buf)) {
        s_rx_len = 0;
        send_error("frame too large");
        return;
    }
    memcpy(s_rx_buf + s_rx_len, data, len);
    s_rx_len += len;

    while (s_rx_len >= FRAME_HEADER_LEN) {
        if (s_rx_buf[0] != PROTO_MAGIC0 || s_rx_buf[1] != PROTO_MAGIC1) {
            /* Resynchronise after a malformed stream. */
            memmove(s_rx_buf, s_rx_buf + 1, s_rx_len - 1);
            s_rx_len--;
            continue;
        }
        uint16_t payload_len = read_le16(s_rx_buf + 4);
        size_t frame_len = FRAME_HEADER_LEN + payload_len;
        if (frame_len > sizeof(s_rx_buf)) {
            s_rx_len = 0;
            send_error("frame too large");
            return;
        }
        if (s_rx_len < frame_len) {
            break;
        }
        process_frame(s_rx_buf, (uint16_t)frame_len);
        memmove(s_rx_buf, s_rx_buf + frame_len, s_rx_len - frame_len);
        s_rx_len -= frame_len;
    }
}

static int gatt_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && attr_handle == s_rx_handle) {
        /* Static buffer: avoid a 1.2 KB array on the NimBLE host task stack. */
        static uint8_t buffer[MAX_FRAME_PAYLOAD];
        uint16_t len = 0;
        int rc = ble_hs_mbuf_to_flat(ctxt->om, buffer, sizeof(buffer), &len);
        if (rc == 0) {
            s_conn_handle = conn_handle;
            rx_feed(buffer, len);
        } else {
            ESP_LOGW(TAG, "gatt write dropped: rc=%d len=%u", rc, (unsigned)len);
        }
    }
    return 0;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_rx_uuid.u,
                .access_cb = gatt_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_rx_handle,
            },
            {
                .uuid = &s_tx_uuid.u,
                .access_cb = gatt_access,
                .flags = BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_tx_handle,
            },
            {0},
        },
    },
    {0},
};

static void start_advertising(void)
{
    if (s_adv_active || s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }

    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &s_svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv fields rc=%d", rc);
        return;
    }

    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.name = (const uint8_t *)s_name;
    rsp.name_len = strlen(s_name);
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "scan rsp fields rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    /* Battery build: advertise slowly (1 s) so the radio stays off most of
     * the time. The manual setup window switches to a fast interval via
     * ble_link_set_fast_adv(), because Wi-Fi retries share the radio there
     * and a slow interval makes connection establishment unreliable. */
    params.itvl_min = s_adv_itvl;
    params.itvl_max = s_adv_itvl;
    uint8_t own_addr_type = BLE_OWN_ADDR_PUBLIC;
    rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "addr type rc=%d", rc);
        return;
    }
    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &params,
                           ble_link_gap_event, NULL);
    if (rc == 0) {
        s_adv_active = true;
        s_adv_retry_ms = 500;
        ESP_LOGI(TAG, "advertising as %s (itvl=%u ms)", s_name,
                 (unsigned)(s_adv_itvl * 5 / 8));
    } else {
        /* Back off instead of hammering start() every 500 ms: a tight retry
         * loop keeps the radio awake and makes the controller state churn. */
        ESP_LOGW(TAG, "adv start rc=%d, retry in %u ms", rc,
                 (unsigned)s_adv_retry_ms);
        if (s_started && s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
            schedule_adv_restart();
            if (s_adv_retry_ms < 5000) {
                s_adv_retry_ms *= 2;
            }
        }
    }
}

void ble_link_set_fast_adv(bool fast)
{
    uint16_t itvl = fast ? 240 : 1600; /* 150 ms vs 1 s */
    if (itvl == s_adv_itvl) {
        return;
    }
    s_adv_itvl = itvl;
    /* Restart an active advertisement so the new interval takes effect. The
     * NimBLE host API is thread-safe, so this is callable from app_main. */
    if (s_adv_active && s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_adv_stop();
        s_adv_active = false;
        start_advertising();
    }
}

static int ble_link_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_adv_active = false;
            s_adv_retry_ms = 500;
            s_img_active = false;
            s_rx_len = 0;
            app_display_set_hold(APP_DISPLAY_HOLD_BLE, true);
            ESP_LOGI(TAG, "connected, mtu=%u", ble_att_mtu(s_conn_handle));
        } else {
            s_adv_active = false;
            s_adv_retry_ms = 500;
            schedule_adv_restart();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected, reason=0x%x", event->disconnect.reason);
        if (s_img_active) {
            app_display_abort();
            s_img_active = false;
        }
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_adv_active = false;
        s_adv_retry_ms = 500;
        s_rx_len = 0;
        app_display_set_hold(APP_DISPLAY_HOLD_BLE, false);
        schedule_adv_restart();
        return 0;

    case BLE_GAP_EVENT_MTU:
        s_conn_handle = event->mtu.conn_handle;
        s_adv_active = false;
        ESP_LOGI(TAG, "mtu updated: %u", event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        s_conn_handle = event->subscribe.conn_handle;
        s_adv_active = false;
        if (event->subscribe.attr_handle == s_tx_handle) {
            ESP_LOGI(TAG, "client subscribed");
            cJSON *hello = cJSON_CreateObject();
            cJSON_AddBoolToObject(hello, "ok", true);
            cJSON_AddStringToObject(hello, "event", "hello");
            cJSON_AddNumberToObject(hello, "mtu", ble_att_mtu(s_conn_handle));
            send_json(hello);
        }
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        s_adv_active = false;
        s_adv_retry_ms = 500;
        /* Restart advertising if the stack is still up (e.g. a cancelled or
         * failed connection attempt can end advertising without a DISCONNECT
         * event). Delayed so teardown of the failed attempt can finish, which
         * avoids ENOMEM races. */
        if (s_started && s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
            schedule_adv_restart();
        }
        return 0;

    default:
        return 0;
    }
}

static void on_sync(void)
{
    s_adv_active = false;
    start_advertising();
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset, reason=%d", reason);
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_link_init(const char *device_name)
{
    ESP_LOGI(TAG, "init start, heap=%u", (unsigned)esp_get_free_heap_size());
    snprintf(s_name, sizeof(s_name), "%s", device_name ? device_name : "iDevice");

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(err));
        return err;
    }
    /* NPL function pointers are only valid after nimble_port_init(). */
    ble_npl_event_init(&s_status_ev, status_ev_cb, NULL);
    ble_npl_callout_init(&s_adv_callout, nimble_port_get_dflt_eventq(),
                         adv_restart_cb, NULL);
    ESP_LOGI(TAG, "nimble_port_init done, heap=%u",
             (unsigned)esp_get_free_heap_size());

    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_att_set_preferred_mtu(517);

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_LOGI(TAG, "GAP/GATT services initialized");

    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_gatt_svcs);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "gatt register rc=%d", rc);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "custom GATT registered");

    ble_svc_gap_device_name_set(s_name);
    nimble_port_freertos_init(host_task);
    s_started = true;
    ESP_LOGI(TAG, "NimBLE started, heap=%u", (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}

void ble_link_deinit(void)
{
    if (!s_started) {
        return;
    }
    s_started = false;
    ble_npl_callout_stop(&s_adv_callout);

    if (s_adv_active) {
        ble_gap_adv_stop();
        s_adv_active = false;
    }
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        vTaskDelay(pdMS_TO_TICKS(200));
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    }
    app_display_set_hold(APP_DISPLAY_HOLD_BLE, false);

    /* Official shutdown sequence: nimble_port_stop() waits for the host task
     * to exit, nimble_port_deinit() shuts the host down and disables +
     * deinits the BT controller, releasing the power-management locks that
     * blocked automatic light sleep. The controller RAM stays reserved: the
     * day BLE window may bring the stack back up later in the same session. */
    nimble_port_stop();
    nimble_port_deinit();

    s_img_active = false;
    s_rx_len = 0;
    ESP_LOGI(TAG, "BLE stopped, heap=%u", (unsigned)esp_get_free_heap_size());
}

bool ble_link_connected(void)
{
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

void ble_link_info_json(cJSON *root)
{
    if (!root) return;
    cJSON *ble = cJSON_AddObjectToObject(root, "ble");
    if (!ble) return;
    cJSON_AddBoolToObject(ble, "connected", ble_link_connected());
    cJSON_AddStringToObject(ble, "name", s_name);
    cJSON_AddNumberToObject(ble, "mtu",
                            s_conn_handle == BLE_HS_CONN_HANDLE_NONE
                                ? 23 : ble_att_mtu(s_conn_handle));
}
