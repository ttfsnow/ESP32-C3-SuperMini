#include "wifi_portal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_core.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "slideshow.h"

static const char *TAG = "wifi";

/* The WiFi page is the same single-page app as the Bluetooth host (copied from
 * host/ble by the web_assets component), only the transport differs. */
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");
extern const uint8_t style_css_start[] asm("_binary_style_css_start");
extern const uint8_t style_css_end[] asm("_binary_style_css_end");
extern const uint8_t app_js_start[] asm("_binary_app_js_start");
extern const uint8_t app_js_end[] asm("_binary_app_js_end");
extern const uint8_t mode_js_start[] asm("_binary_mode_js_start");
extern const uint8_t mode_js_end[] asm("_binary_mode_js_end");
extern const uint8_t qrcode_min_js_start[] asm("_binary_qrcode_min_js_start");
extern const uint8_t qrcode_min_js_end[] asm("_binary_qrcode_min_js_end");
extern const uint8_t cal_font_js_start[] asm("_binary_cal_font_js_start");
extern const uint8_t cal_font_js_end[] asm("_binary_cal_font_js_end");
extern const uint8_t cal_font42_js_start[] asm("_binary_cal_font42_js_start");
extern const uint8_t cal_font42_js_end[] asm("_binary_cal_font42_js_end");

static bool s_wifi_started;
static bool s_ap_enabled;
static bool s_sta_enabled;
static bool s_netif_ready;
static bool s_sta_connected;
static uint8_t s_sta_reason;
static uint8_t s_sta_slot;    /* credential slot currently in use */
static uint8_t s_sta_retries; /* failed attempts on that slot */
static char s_ip[16] = "0.0.0.0";
static httpd_handle_t s_http;
static esp_timer_handle_t s_retry_timer;
static esp_event_handler_instance_t s_wifi_handler;
static esp_event_handler_instance_t s_ip_handler;
static wifi_portal_action_cb_t s_cal_refresh;
static wifi_portal_action_cb_t s_cal_changed;
static wifi_portal_info_cb_t s_cal_info;

void wifi_portal_set_calendar_hooks(wifi_portal_action_cb_t refresh,
                                    wifi_portal_action_cb_t config_changed,
                                    wifi_portal_info_cb_t info)
{
    s_cal_refresh = refresh;
    s_cal_changed = config_changed;
    s_cal_info = info;
}

/* ------------------------------------------------------------------ */
/* STA credentials: several networks, tried in order                   */
/* ------------------------------------------------------------------ */

static int sta_first_slot(void)
{
    for (int i = 0; i < APP_STA_MAX; i++) {
        if (app_config_sta_ssid((uint8_t)i)[0] != '\0') {
            return i;
        }
    }
    return -1;
}

static int sta_next_slot(int from)
{
    for (int step = 1; step <= APP_STA_MAX; step++) {
        int slot = (from + step) % APP_STA_MAX;
        if (app_config_sta_ssid((uint8_t)slot)[0] != '\0') {
            return slot;
        }
    }
    return -1;
}

static esp_err_t apply_sta_slot(int slot, bool reconnect)
{
    const char *ssid = app_config_sta_ssid((uint8_t)slot);
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }
    const char *pass = app_config_sta_password((uint8_t)slot);
    wifi_config_t sta_cfg;
    memset(&sta_cfg, 0, sizeof(sta_cfg));
    strlcpy((char *)sta_cfg.sta.ssid, ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, pass ? pass : "",
            sizeof(sta_cfg.sta.password));
    /* Keep the default (accept any) authentication mode. Pinning WPA2 here
     * makes WPA2/WPA3 mixed-mode routers fail with a 4-way handshake timeout
     * even when the password is correct. */
    sta_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    if (err == ESP_OK) {
        s_sta_slot = (uint8_t)slot;
        s_sta_retries = 0;
        ESP_LOGI(TAG, "STA slot %d: '%s' (2.4 GHz only)", slot, ssid);
        if (reconnect) {
            esp_wifi_connect();
        }
    }
    return err;
}

static void sta_retry_cb(void *arg)
{
    (void)arg;
    if (s_sta_connected) {
        return;
    }
    int slot = (int)s_sta_slot;
    if (app_config_sta_ssid((uint8_t)slot)[0] == '\0') {
        slot = sta_first_slot();
        if (slot < 0) {
            return;
        }
        apply_sta_slot(slot, true);
        return;
    }
    if (s_sta_retries == 0) {
        s_sta_retries = 1;
        ESP_LOGI(TAG, "retrying STA '%s'", app_config_sta_ssid((uint8_t)slot));
        esp_wifi_connect();
        return;
    }
    int next = sta_next_slot(slot);
    if (next < 0 || next == slot) {
        esp_wifi_connect();
        return;
    }
    ESP_LOGI(TAG, "switching to fallback STA '%s'",
             app_config_sta_ssid((uint8_t)next));
    apply_sta_slot(next, true);
}

static void schedule_sta_retry(void)
{
    if (!s_retry_timer) {
        return;
    }
    esp_timer_stop(s_retry_timer);
    esp_timer_start_once(s_retry_timer, 5 * 1000 * 1000);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START: {
            int slot = sta_first_slot();
            if (slot >= 0) {
                apply_sta_slot(slot, true);
            }
            break;
        }
        case WIFI_EVENT_STA_DISCONNECTED: {
            /* The reason code is the only way to tell a wrong password
             * (15/202) from a weak signal (200), a full/router-side rejection
             * (5) or an AP-side block, so always log it. */
            const wifi_event_sta_disconnected_t *ev =
                (const wifi_event_sta_disconnected_t *)data;
            const char *ssid = app_config_sta_ssid(s_sta_slot);
            ESP_LOGW(TAG, "STA '%s' disconnected, reason=%u", ssid, ev ? ev->reason : 0);
            s_sta_reason = ev ? ev->reason : 0;
            if (ev && ev->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT) {
                if (app_config_sta_password(s_sta_slot)[0] == '\0') {
                    ESP_LOGW(TAG, "saved STA password is EMPTY, re-enter it in settings");
                } else {
                    ESP_LOGW(TAG, "4-way handshake timeout: wrong password or "
                                  "router requires WPA3/PMF");
                }
            } else if (ev && ev->reason == WIFI_REASON_NO_AP_FOUND) {
                ESP_LOGW(TAG, "AP not found: check the SSID, and note that the "
                              "ESP32-C3 only supports 2.4 GHz networks "
                              "(a 'xxx_5G' SSID can never be joined)");
            }
            s_sta_connected = false;
            snprintf(s_ip, sizeof(s_ip), "%s", "0.0.0.0");
            if (ssid[0] != '\0') {
                schedule_sta_retry();
            }
            break;
        }
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        s_sta_connected = true;
        s_sta_reason = 0;
        s_sta_retries = 0;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "STA connected, IP %s", s_ip);
    }
}

static void fill_ap_config(wifi_config_t *wifi_cfg, const app_config_t *cfg)
{
    memset(wifi_cfg, 0, sizeof(*wifi_cfg));
    strlcpy((char *)wifi_cfg->ap.ssid, cfg->ap_ssid, sizeof(wifi_cfg->ap.ssid));
    wifi_cfg->ap.ssid_len = strlen((char *)wifi_cfg->ap.ssid);
    strlcpy((char *)wifi_cfg->ap.password, cfg->ap_password,
            sizeof(wifi_cfg->ap.password));
    wifi_cfg->ap.channel = 1;
    wifi_cfg->ap.max_connection = 4;
    wifi_cfg->ap.authmode = strlen(cfg->ap_password) >= 8 ? WIFI_AUTH_WPA2_PSK
                                                          : WIFI_AUTH_OPEN;
    if (wifi_cfg->ap.authmode == WIFI_AUTH_WPA2_PSK &&
        strlen((char *)wifi_cfg->ap.password) > 63) {
        wifi_cfg->ap.authmode = WIFI_AUTH_OPEN;
    }
}

esp_err_t wifi_portal_apply_config(void)
{
    if (!s_wifi_started) {
        return ESP_ERR_INVALID_STATE;
    }
    const app_config_t *cfg = app_config_get();
    esp_err_t err = ESP_OK;

    if (s_ap_enabled) {
        wifi_config_t ap_cfg;
        fill_ap_config(&ap_cfg, cfg);
        err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "AP config: %s", esp_err_to_name(err));
            return err;
        }
    }

    if (s_sta_enabled) {
        int slot = sta_first_slot();
        if (slot >= 0) {
            err = apply_sta_slot(slot, false);
            if (err == ESP_OK) {
                esp_wifi_disconnect();
                vTaskDelay(pdMS_TO_TICKS(100));
                esp_wifi_connect();
            }
        } else {
            esp_wifi_disconnect();
            s_sta_connected = false;
            snprintf(s_ip, sizeof(s_ip), "%s", "0.0.0.0");
            err = ESP_OK;
        }
    }

    ESP_LOGI(TAG, "Wi-Fi settings applied (AP=%s, %u STA network(s), first=%s)",
             s_ap_enabled ? cfg->ap_ssid : "off",
             (unsigned)app_config_sta_count(),
             s_sta_enabled ? (app_config_sta_count() ? app_config_sta_ssid(0) : "(none)")
                           : "off");
    return err;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root, const char *status)
{
    if (!root) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
        return ESP_FAIL;
    }
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
        return ESP_FAIL;
    }
    if (status) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, body, strlen(body));
    free(body);
    return err;
}

static esp_err_t send_simple_error(httpd_req_t *req, const char *status,
                                   const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
        return ESP_FAIL;
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", message);
    return send_json(req, root, status);
}

static cJSON *make_info_json(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    cJSON_AddStringToObject(root, "device_id", app_device_id());
    cJSON_AddStringToObject(root, "device_name", app_device_name());
    cJSON_AddStringToObject(root, "version", APP_VERSION);
    cJSON_AddStringToObject(root, "transport", "wifi");
    cJSON_AddNumberToObject(root, "free_heap", esp_get_free_heap_size());
    cJSON *panel_json = app_display_info_json();
    if (panel_json) {
        cJSON_AddItemToObject(root, "panel", panel_json);
    }
    cJSON *config_json = app_config_to_json();
    if (config_json) {
        cJSON_AddItemToObject(root, "config", config_json);
    }

    cJSON *panels = cJSON_AddArrayToObject(root, "panels");
    for (int i = 0; i < EPD_PANEL_COUNT; i++) {
        const epd_panel_info_t *panel = epd_panel_get((uint8_t)i);
        if (!panel) continue;
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", panel->id);
        cJSON_AddStringToObject(item, "name", panel->name);
        cJSON_AddNumberToObject(item, "width", panel->width);
        cJSON_AddNumberToObject(item, "height", panel->height);
        cJSON_AddNumberToObject(item, "colors", panel->colors);
        cJSON_AddItemToArray(panels, item);
    }

    wifi_portal_info_json(root);
    if (s_cal_info) {
        s_cal_info(root);
    }
    slideshow_info_json(root);
    return root;
}

typedef struct {
    const char *uri;
    const char *mime;
    const uint8_t *start;
    const uint8_t *end;
} web_asset_t;

static const web_asset_t s_assets[] = {
    {"/", "text/html; charset=utf-8", index_html_start, index_html_end},
    {"/index.html", "text/html; charset=utf-8", index_html_start, index_html_end},
    {"/style.css", "text/css; charset=utf-8", style_css_start, style_css_end},
    {"/app.js", "application/javascript; charset=utf-8", app_js_start, app_js_end},
    {"/mode.js", "application/javascript; charset=utf-8", mode_js_start, mode_js_end},
    {"/qrcode.min.js", "application/javascript; charset=utf-8",
     qrcode_min_js_start, qrcode_min_js_end},
    {"/cal_font.js", "application/javascript; charset=utf-8",
     cal_font_js_start, cal_font_js_end},
    {"/cal_font42.js", "application/javascript; charset=utf-8",
     cal_font42_js_start, cal_font42_js_end},
};

static esp_err_t asset_get(httpd_req_t *req)
{
    for (size_t i = 0; i < sizeof(s_assets) / sizeof(s_assets[0]); i++) {
        if (strcmp(req->uri, s_assets[i].uri) == 0) {
            httpd_resp_set_type(req, s_assets[i].mime);
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            return httpd_resp_send(req, (const char *)s_assets[i].start,
                                   s_assets[i].end - s_assets[i].start);
        }
    }
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
    return ESP_FAIL;
}

static esp_err_t info_get(httpd_req_t *req)
{
    return send_json(req, make_info_json(), NULL);
}

static esp_err_t status_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "busy", app_display_busy());
    cJSON_AddItemToObject(root, "panel", app_display_info_json());
    return send_json(req, root, NULL);
}

static int read_body(httpd_req_t *req, char *buffer, size_t capacity)
{
    size_t total = req->content_len;
    if (total >= capacity) {
        return -1;
    }
    size_t offset = 0;
    while (offset < total) {
        int r = httpd_req_recv(req, buffer + offset, total - offset);
        if (r <= 0) {
            return -1;
        }
        offset += (size_t)r;
    }
    buffer[total] = '\0';
    return (int)total;
}

static esp_err_t config_get(httpd_req_t *req)
{
    return send_json(req, app_config_to_json(), NULL);
}

static esp_err_t config_post(httpd_req_t *req)
{
    char body[2048];
    int len = read_body(req, body, sizeof(body));
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body");
        return ESP_FAIL;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json");
        return ESP_FAIL;
    }
    bool reboot = false;
    esp_err_t err = app_config_apply_json(root, &reboot);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save");
        return ESP_FAIL;
    }
    wifi_portal_apply_config();
    if (s_cal_changed) {
        s_cal_changed();
    }
    /* Let the power manager re-evaluate the carousel timer right away
     * instead of waiting for the next BLE-window evaluation. */
    slideshow_config_applied();

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "reboot_required", reboot);
    cJSON_AddItemToObject(resp, "config", app_config_to_json());
    return send_json(req, resp, NULL);
}

static esp_err_t image_post(httpd_req_t *req)
{
    /* Optional query: ?slot=1..8 (store into a carousel flash slot; 0/absent
     * = show immediately) and &show=1 (refresh the panel after storing). */
    int slot = 0;
    int show_after = 0;
    char query[48];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char value[8];
        if (httpd_query_key_value(query, "slot", value, sizeof(value)) == ESP_OK) {
            slot = atoi(value);
        }
        if (httpd_query_key_value(query, "show", value, sizeof(value)) == ESP_OK) {
            show_after = atoi(value);
        }
    }
    if (slot < 0 || slot > SLIDESHOW_SLOTS) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad slot");
        return ESP_FAIL;
    }

    if (req->content_len != app_display_plane_bytes() &&
        req->content_len != app_display_plane_bytes() * 2) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad image size");
        return ESP_FAIL;
    }
    if (slot > 0 && req->content_len != app_display_plane_bytes() * 2) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "slot needs both planes");
        return ESP_FAIL;
    }
    if (!app_display_begin(req->content_len)) {
        return send_simple_error(req, "409 Conflict", "display busy");
    }

    uint8_t *buffer = app_display_buffer(NULL);
    if (!buffer) {
        app_display_abort();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no buffer");
        return ESP_FAIL;
    }

    size_t offset = 0;
    while (offset < req->content_len) {
        int r = httpd_req_recv(req, (char *)buffer + offset, req->content_len - offset);
        if (r <= 0) {
            app_display_abort();
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "short body");
            return ESP_FAIL;
        }
        offset += (size_t)r;
    }
    if (slot > 0) {
        esp_err_t err = slideshow_store_slot((uint8_t)(slot - 1), buffer, offset);
        if (err != ESP_OK) {
            app_display_abort();
            return send_simple_error(req, "500 Internal Server Error",
                                     "slot write failed");
        }
        if (!show_after) {
            app_display_abort(); /* release the staging buffer, no refresh */
            cJSON *resp = cJSON_CreateObject();
            cJSON_AddBoolToObject(resp, "ok", true);
            cJSON_AddNumberToObject(resp, "slot", slot);
            cJSON_AddBoolToObject(resp, "stored", true);
            return send_json(req, resp, "202 Accepted");
        }
        /* The preview puts this slot on screen: the carousel resumes after
         * it instead of showing it again. */
        slideshow_set_current((uint8_t)(slot - 1));
        /* fall through: submit refreshes the stored frame as a preview */
    }
    if (!app_display_set_received(offset) || !app_display_submit()) {
        app_display_abort();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "submit");
        return ESP_FAIL;
    }
    /* User-uploaded frame: suppress the nightly 3:00 calendar refresh. */
    app_display_set_user_content(true);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "queued", true);
    if (slot > 0) {
        cJSON_AddNumberToObject(resp, "slot", slot);
        cJSON_AddBoolToObject(resp, "stored", true);
    }
    return send_json(req, resp, "202 Accepted");
}

static esp_err_t clear_post(httpd_req_t *req)
{
    if (!app_display_clear()) {
        return send_simple_error(req, "409 Conflict", "display busy");
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json(req, resp, "202 Accepted");
}

static esp_err_t test_post(httpd_req_t *req)
{
    if (!app_display_test_pattern()) {
        return send_simple_error(req, "409 Conflict", "display busy");
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json(req, resp, "202 Accepted");
}

static esp_err_t calendar_post(httpd_req_t *req)
{
    if (s_cal_refresh) {
        s_cal_refresh();
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json(req, resp, "202 Accepted");
}

static esp_err_t sleep_post(httpd_req_t *req)
{
    bool ok = app_display_sleep();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", ok);
    return send_json(req, resp, ok ? NULL : "409 Conflict");
}

static esp_err_t reboot_post(httpd_req_t *req)
{
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    send_json(req, resp, NULL);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return ESP_OK;
}

static esp_err_t favicon_get(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static void register_handlers(void)
{
    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = asset_get},
        {.uri = "/index.html", .method = HTTP_GET, .handler = asset_get},
        {.uri = "/style.css", .method = HTTP_GET, .handler = asset_get},
        {.uri = "/app.js", .method = HTTP_GET, .handler = asset_get},
        {.uri = "/mode.js", .method = HTTP_GET, .handler = asset_get},
        {.uri = "/qrcode.min.js", .method = HTTP_GET, .handler = asset_get},
        {.uri = "/cal_font.js", .method = HTTP_GET, .handler = asset_get},
        {.uri = "/cal_font42.js", .method = HTTP_GET, .handler = asset_get},
        {.uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_get},
        {.uri = "/api/info", .method = HTTP_GET, .handler = info_get},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
        {.uri = "/api/config", .method = HTTP_GET, .handler = config_get},
        {.uri = "/api/config", .method = HTTP_POST, .handler = config_post},
        {.uri = "/api/image", .method = HTTP_POST, .handler = image_post},
        {.uri = "/api/clear", .method = HTTP_POST, .handler = clear_post},
        {.uri = "/api/test", .method = HTTP_POST, .handler = test_post},
        {.uri = "/api/calendar", .method = HTTP_POST, .handler = calendar_post},
        {.uri = "/api/sleep", .method = HTTP_POST, .handler = sleep_post},
        {.uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_http, &uris[i]);
    }
}

static esp_err_t start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 24;
    /* LWIP_MAX_SOCKETS is 8 in sdkconfig; the server keeps 3 internally. */
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.stack_size = 8192;
    config.recv_wait_timeout = 20;
    config.send_wait_timeout = 20;
    esp_err_t err = httpd_start(&s_http, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }
    register_handlers();
    ESP_LOGI(TAG, "HTTP server on http://192.168.4.1");
    return ESP_OK;
}

esp_err_t wifi_portal_start_mode(bool ap_enable, bool sta_enable)
{
    if (s_wifi_started) {
        return ESP_OK;
    }
    if (!ap_enable && !sta_enable) {
        return ESP_ERR_INVALID_ARG;
    }
    const app_config_t *cfg = app_config_get();

    if (!s_netif_ready) {
        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        if (ap_enable) {
            esp_netif_create_default_wifi_ap();
        }
        if (sta_enable) {
            esp_netif_create_default_wifi_sta();
        }
        s_netif_ready = true;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi init: %s", esp_err_to_name(err));
        return err;
    }

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                        wifi_event_handler, NULL, &s_wifi_handler);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                        wifi_event_handler, NULL, &s_ip_handler);

    esp_timer_create_args_t timer_args = {
        .callback = sta_retry_cb,
        .name = "sta_retry",
    };
    if (esp_timer_create(&timer_args, &s_retry_timer) != ESP_OK) {
        s_retry_timer = NULL;
    }

    wifi_mode_t mode = (ap_enable && sta_enable) ? WIFI_MODE_APSTA
                        : (ap_enable ? WIFI_MODE_AP : WIFI_MODE_STA);
    err = esp_wifi_set_mode(mode);
    if (err == ESP_OK && ap_enable) {
        wifi_config_t ap_cfg;
        fill_ap_config(&ap_cfg, cfg);
        err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    }
    int first_slot = sta_enable ? sta_first_slot() : -1;
    if (err == ESP_OK && first_slot >= 0) {
        /* apply_sta_slot() also remembers the slot, the actual connect happens
         * on WIFI_EVENT_STA_START once the driver is running. */
        err = apply_sta_slot(first_slot, false);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi start: %s", esp_err_to_name(err));
        wifi_portal_stop();
        return err;
    }

    s_ap_enabled = ap_enable;
    s_sta_enabled = sta_enable;
    s_wifi_started = true;

    if (sta_enable) {
        /* Keep the station radio asleep between DTIM windows. Station-only
         * wakes (03:00 refresh) can use the deepest modem sleep; the setup
         * window keeps a shorter interval so the web page stays responsive. */
        esp_wifi_set_ps(ap_enable ? WIFI_PS_MIN_MODEM : WIFI_PS_MAX_MODEM);
    }

    if (ap_enable) {
        start_http_server();
        ESP_LOGI(TAG, "AP SSID: %s password: %s", cfg->ap_ssid,
                 cfg->ap_password[0] ? cfg->ap_password : "(open)");
    }
    if (app_config_sta_count() > 0) {
        for (uint8_t i = 0; i < APP_STA_MAX; i++) {
            if (app_config_sta_ssid(i)[0]) {
                ESP_LOGI(TAG, "STA target %u: '%s' (2.4 GHz only)", (unsigned)i,
                         app_config_sta_ssid(i));
            }
        }
    } else if (sta_enable) {
        ESP_LOGW(TAG, "no STA network configured, the device will stay on the AP only");
    }
    return ESP_OK;
}

esp_err_t wifi_portal_start(void)
{
    return wifi_portal_start_mode(true, true);
}

void wifi_portal_stop(void)
{
    if (s_http) {
        httpd_stop(s_http);
        s_http = NULL;
    }
    if (s_retry_timer) {
        esp_timer_stop(s_retry_timer);
        esp_timer_delete(s_retry_timer);
        s_retry_timer = NULL;
    }
    if (s_wifi_handler) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              s_wifi_handler);
        s_wifi_handler = NULL;
    }
    if (s_ip_handler) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              s_ip_handler);
        s_ip_handler = NULL;
    }
    if (s_wifi_started) {
        esp_wifi_stop();
        s_wifi_started = false;
    }
    esp_wifi_deinit();
    s_ap_enabled = false;
    s_sta_enabled = false;
    s_sta_connected = false;
    s_sta_reason = 0;
    snprintf(s_ip, sizeof(s_ip), "%s", "0.0.0.0");
    ESP_LOGI(TAG, "Wi-Fi stopped");
}

bool wifi_portal_started(void)
{
    return s_wifi_started;
}

uint8_t wifi_portal_sta_reason(void)
{
    return s_sta_reason;
}

void wifi_portal_info_json(cJSON *root)
{
    if (!root) {
        return;
    }
    const app_config_t *cfg = app_config_get();
    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    if (!wifi) {
        return;
    }
    cJSON_AddStringToObject(wifi, "ap_ssid", cfg->ap_ssid);
    cJSON_AddStringToObject(wifi, "ap_ip", "192.168.4.1");
    cJSON_AddBoolToObject(wifi, "wifi_on", s_wifi_started);
    cJSON_AddBoolToObject(wifi, "ap_enabled", s_ap_enabled);
    cJSON_AddBoolToObject(wifi, "sta_enabled", s_sta_enabled);
    cJSON_AddBoolToObject(wifi, "sta_configured", app_config_sta_count() > 0);
    cJSON_AddBoolToObject(wifi, "sta_connected", s_sta_connected);
    cJSON_AddStringToObject(wifi, "sta_ip", s_ip);
    cJSON_AddStringToObject(wifi, "sta_ssid", app_config_sta_ssid(s_sta_slot));
    cJSON_AddNumberToObject(wifi, "sta_slot", s_sta_slot);
    cJSON_AddNumberToObject(wifi, "sta_count", app_config_sta_count());
    cJSON_AddNumberToObject(wifi, "sta_reason", s_sta_reason);
    cJSON_AddNumberToObject(wifi, "free_heap", esp_get_free_heap_size());

    wifi_ap_record_t ap;
    if (s_sta_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddNumberToObject(wifi, "rssi", ap.rssi);
    }
}

const char *wifi_portal_ip(void)
{
    return s_ip;
}

bool wifi_portal_sta_connected(void)
{
    return s_sta_connected;
}
