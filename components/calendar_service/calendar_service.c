#include "calendar_service.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_core.h"
#include "calendar.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "miniz.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "slideshow.h"
#include "wifi_portal.h"

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

static const char *TAG = "calendar";
static const char *NVS_NAMESPACE = "epd";
static const char *NVS_WX_KEY = "wx";
static const char *SNTP_SERVER = "ntp.aliyun.com";

#define WX_CACHE_MAGIC 0x57584332u /* "WXC2": cal_weather_t grew text fields */

/* QWeather serves different CA chains depending on the configured host:
 * devapi/api/geoapi.qweather.com answer with a Sectigo chain
 * (DV R36 -> Root R46 -> USERTrust RSA), while dedicated
 * *.re.qweatherapi.com hosts answer with Let's Encrypt
 * (YR2 -> ISRG Root YR, cross-signed by ISRG Root X1). A single pinned root
 * can only verify one of the two families, which made the weather fetch fail
 * depending on the host/CDN edge. The certificate bundle already compiled
 * into the firmware carries both families, so trust the bundle instead. */

/* QWeather retired its shared public hosts in 2026 (devapi.qweather.com on
 * 2026-01-01, api/geoapi.qweather.com on 2026-06-01); requests to them now
 * fail with 403 Invalid Host. Every account uses its own dedicated API Host
 * from the QWeather console, e.g. abc123.re.qweatherapi.com. The host is
 * user-configurable; a full http(s):// URL is accepted and normalised. */
static bool host_is_retired(const char *host)
{
    static const char *const retired[] = {
        "devapi.qweather.com", "api.qweather.com", "geoapi.qweather.com",
    };
    char h[64];
    size_t i = 0;
    while (host[i] && i + 1 < sizeof(h)) {
        h[i] = (char)tolower((unsigned char)host[i]);
        i++;
    }
    h[i] = '\0';
    while (i > 0 && h[i - 1] == '/') {
        h[--i] = '\0';
    }
    for (size_t k = 0; k < sizeof(retired) / sizeof(retired[0]); k++) {
        if (strcmp(h, retired[k]) == 0) {
            return true;
        }
    }
    return false;
}

static void wx_base(char *out, size_t n)
{
    const app_config_t *cfg = app_config_get();
    const char *p = cfg->weather_host;
    if (strncmp(p, "https://", 8) == 0) {
        p += 8;
    } else if (strncmp(p, "http://", 7) == 0) {
        p += 7;
    }
    size_t len = strlen(p);
    while (len > 0 && p[len - 1] == '/') {
        len--;
    }
    snprintf(out, n, "https://%.*s", (int)len, p);
}

typedef struct {
    uint32_t magic;
    cal_weather_t wx;
} wx_cache_t;

static cal_weather_t s_wx;
static char s_wx_error[192];
static int s_http_status;
static bool s_sntp_started;
static volatile bool s_sntp_done;
static volatile bool s_force;
static volatile bool s_user_refresh;
static volatile bool s_config_dirty;
static bool s_pending;
static bool s_force_fetch;
static bool s_show_no_wifi_hint;
static bool s_task_created;
static SemaphoreHandle_t s_wake;
static SemaphoreHandle_t s_done;
static uint32_t s_last_attempt;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static void apply_timezone(void)
{
    const app_config_t *cfg = app_config_get();
    char tz[16];
    snprintf(tz, sizeof(tz), "CST%+d", -(int)cfg->tz_hours);
    setenv("TZ", tz, 1);
    tzset();
}

static bool time_ready(void)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int year = lt.tm_year + 1900;
    return year >= 2024 && year < 2100;
}

static int32_t local_wall_time(void)
{
    return (int32_t)time(NULL) + (int32_t)app_config_get()->tz_hours * 3600;
}

static bool has_weather_config(void)
{
    const app_config_t *cfg = app_config_get();
    return cfg->weather_key[0] != '\0' && cfg->weather_city[0] != '\0' &&
           cfg->weather_host[0] != '\0';
}

static bool is_location_id(const char *s)
{
    size_t n = strlen(s);
    if (n < 5 || n > 12) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

static void url_encode(const char *src, char *dst, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 4 < cap; p++) {
        if (*p < 0x80 && (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~')) {
            dst[o++] = (char)*p;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[*p >> 4];
            dst[o++] = hex[*p & 0x0F];
        }
    }
    dst[o] = '\0';
}

static cJSON *json_get(const cJSON *root, const char *key)
{
    return cJSON_GetObjectItemCaseSensitive(root, key);
}

static int json_int(const cJSON *root, const char *key, int def)
{
    const cJSON *item = json_get(root, key);
    if (!item) {
        return def;
    }
    if (cJSON_IsNumber(item)) {
        return item->valueint;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        return atoi(item->valuestring);
    }
    return def;
}

static void json_str(const cJSON *root, const char *key, char *out, size_t cap)
{
    const cJSON *item = json_get(root, key);
    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(out, cap, "%s", item->valuestring);
    }
}

static bool qweather_ok(const cJSON *root)
{
    const cJSON *code = json_get(root, "code");
    if (cJSON_IsString(code) && code->valuestring) {
        return strcmp(code->valuestring, "200") == 0;
    }
    if (cJSON_IsNumber(code)) {
        return code->valueint == 200;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* HTTP / QWeather                                                     */
/* ------------------------------------------------------------------ */

/* QWeather's CDN ignores Accept-Encoding: identity and always sends gzip.
 * Strip the gzip wrapper and inflate the deflate stream with the ROM tinfl. */
static int gunzip_inplace(char *buf, int len, size_t cap)
{
    if (len < 18 || (uint8_t)buf[0] != 0x1f || (uint8_t)buf[1] != 0x8b) {
        return len;
    }
    uint8_t *in = (uint8_t *)buf;
    int flg = in[3];
    int pos = 10;
    if (flg & 4) {  /* FEXTRA */
        if (pos + 2 > len) return len;
        int xlen = in[pos] | (in[pos + 1] << 8);
        pos += 2 + xlen;
    }
    if ((flg & 8) && pos < len) {  /* FNAME */
        while (pos < len && in[pos]) pos++;
        pos++;
    }
    if ((flg & 16) && pos < len) { /* FCOMMENT */
        while (pos < len && in[pos]) pos++;
        pos++;
    }
    if (flg & 2) pos += 2;          /* FHCRC */
    int end = len - 8;              /* trailer: crc32 + isize */
    if (pos >= end) return len;

    char *out = malloc(cap);
    if (!out) return len;
    size_t n = tinfl_decompress_mem_to_mem(out, cap, buf + pos, (size_t)(end - pos),
                                           TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (n == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) {
        free(out);
        return len;
    }
    memcpy(buf, out, n);
    free(out);
    return (int)n;
}

static int http_get(const char *url, char *buf, size_t cap)
{
    s_http_status = 0;
    esp_http_client_config_t config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 8000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return -1;
    }
    esp_http_client_set_header(client, "Accept", "application/json");
    /* QWeather may answer with gzip; ask for identity so the body is parseable
     * without extra decompression support. */
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        int tls_code = 0;
        int tls_flags = 0;
        esp_http_client_get_and_clear_last_tls_error(client, &tls_code, &tls_flags);
        ESP_LOGW(TAG, "open %s: %s (tls=0x%x flags=0x%x)", url, esp_err_to_name(err),
                 tls_code, tls_flags);
        esp_http_client_cleanup(client);
        return -2;
    }
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    s_http_status = status;
    if (status != 200) {
        char err_body[256];
        int n = 0;
        while (n < (int)sizeof(err_body) - 1) {
            int r = esp_http_client_read(client, err_body + n,
                                         (int)sizeof(err_body) - 1 - n);
            if (r <= 0) {
                break;
            }
            n += r;
        }
        err_body[n] = '\0';
        n = gunzip_inplace(err_body, n, sizeof(err_body));
        err_body[n] = '\0';
        ESP_LOGW(TAG, "http %d from %s: %.200s", status, url, err_body);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return -3;
    }
    int total = 0;
    while (total < (int)cap - 1) {
        int r = esp_http_client_read(client, buf + total, (int)cap - 1 - total);
        if (r <= 0) {
            break;
        }
        total += r;
    }
    total = gunzip_inplace(buf, total, cap);
    buf[total] = '\0';
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return total;
}

static bool resolve_city(const app_config_t *cfg, const char *base,
                         char *out, size_t cap)
{
    if (is_location_id(cfg->weather_city)) {
        snprintf(out, cap, "%s", cfg->weather_city);
        return true;
    }

    char *enc = malloc(3 * strlen(cfg->weather_city) + 4);
    char *body = malloc(4096);
    if (!enc || !body) {
        free(enc);
        free(body);
        return false;
    }
    url_encode(cfg->weather_city, enc, 3 * strlen(cfg->weather_city) + 4);

    char url[320];
    snprintf(url, sizeof(url), "%s/geo/v2/city/lookup?location=%s&number=1&lang=zh&key=%s",
             base, enc, cfg->weather_key);
    free(enc);

    int len = http_get(url, body, 4096);
    bool ok = false;
    if (len > 0) {
        cJSON *root = cJSON_Parse(body);
        if (root) {
            if (qweather_ok(root)) {
                const cJSON *loc = json_get(root, "location");
                if (cJSON_IsArray(loc) && cJSON_GetArraySize(loc) > 0) {
                    json_str(cJSON_GetArrayItem(loc, 0), "id", out, cap);
                    ok = out[0] != '\0';
                }
            } else {
                const cJSON *code = json_get(root, "code");
                ESP_LOGW(TAG, "geo lookup failed, code=%s",
                         cJSON_IsString(code) ? code->valuestring : "?");
            }
            cJSON_Delete(root);
        }
    }
    free(body);
    return ok;
}

static void copy_forecast(cal_weather_t *wx, const cJSON *daily)
{
    int count = cJSON_GetArraySize(daily);
    if (count > 3) {
        count = 3;
    }
    wx->forecast_count = (uint8_t)count;
    for (int i = 0; i < count; i++) {
        const cJSON *day = cJSON_GetArrayItem(daily, i);
        wx->high[i] = (int8_t)MAX(-99, MIN(99, json_int(day, "tempMax", 0)));
        wx->low[i] = (int8_t)MAX(-99, MIN(99, json_int(day, "tempMin", 0)));
        wx->icons[i] = (uint16_t)json_int(day, "iconDay", 0);
        wx->humidity_day[i] = (uint8_t)MAX(0, MIN(100, json_int(day, "humidity", 0)));
        wx->wind_scale_day[i] = (uint8_t)MAX(0, MIN(17, json_int(day, "windScaleDay", 0)));
        json_str(day, "textDay", wx->text_day[i], sizeof(wx->text_day[i]));
        json_str(day, "windDirDay", wx->wind_dir_day[i], sizeof(wx->wind_dir_day[i]));
        char date[16] = {0};
        json_str(day, "fxDate", date, sizeof(date));
        int y = 0, m = 0, d = 0;
        if (sscanf(date, "%d-%d-%d", &y, &m, &d) == 3) {
            wx->fmonth[i] = (uint8_t)m;
            wx->fday[i] = (uint8_t)d;
        }
    }
}

static bool fetch_weather(bool force)
{
    const app_config_t *cfg = app_config_get();
    if (!has_weather_config()) {
        return false;
    }
    uint32_t now = (uint32_t)time(NULL);
    if (!force && s_last_attempt && now - s_last_attempt < 60) {
        return false;
    }
    s_last_attempt = now;
    s_wx_error[0] = '\0';
    s_http_status = 0;

    char base[96];
    wx_base(base, sizeof(base));
    if (host_is_retired(cfg->weather_host) ||
        host_is_retired(base + (strncmp(base, "https://", 8) == 0 ? 8 : 0))) {
        snprintf(s_wx_error, sizeof(s_wx_error),
                 "和风 API Host 已停服（%s），请填写控制台专属 API Host",
                 cfg->weather_host);
        ESP_LOGW(TAG, "weather host '%s' was retired by QWeather; set your dedicated API Host",
                 cfg->weather_host);
        return false;
    }

    char loc[40] = {0};
    if (!resolve_city(cfg, base, loc, sizeof(loc))) {
        snprintf(s_wx_error, sizeof(s_wx_error),
                 "城市解析失败（检查城市、Key 和 API Host）");
        ESP_LOGW(TAG, "weather: cannot resolve city (http=%d)", s_http_status);
        return false;
    }

    char url[320];
    char *body = malloc(4096);
    if (!body) {
        return false;
    }

    snprintf(url, sizeof(url), "%s/v7/weather/now?location=%s&lang=zh&key=%s",
             base, loc, cfg->weather_key);
    ESP_LOGI(TAG, "weather fetch: heap free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    int len = http_get(url, body, 4096);
    if (len <= 0) {
        /* The TLS handshake can die with PSA_ERROR_INSUFFICIENT_MEMORY (-141)
         * in the x509 signature check when the setup-window stacks (AP+STA+
         * BLE+httpd) leave only a fragmented heap. The failed context frees
         * its buffers on cleanup, so one retry usually gets a contiguous
         * block and succeeds. */
        ESP_LOGW(TAG, "weather now open failed (heap free=%u largest=%u), retrying",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        vTaskDelay(pdMS_TO_TICKS(2000));
        len = http_get(url, body, 4096);
    }
    cJSON *now_root = len > 0 ? cJSON_Parse(body) : NULL;
    if (!now_root || !qweather_ok(now_root)) {
        if (s_http_status == 403) {
            snprintf(s_wx_error, sizeof(s_wx_error),
                     "和风返回 403（检查 API Host、凭据限制、额度，或查看串口日志）");
        } else if (s_http_status == 401) {
            snprintf(s_wx_error, sizeof(s_wx_error),
                     "和风返回 401（Key 无效，请使用项目 API KEY 凭据）");
        } else {
            snprintf(s_wx_error, sizeof(s_wx_error),
                     "天气请求失败（HTTP %d，检查网络/Key/城市/API Host）",
                     s_http_status);
        }
        ESP_LOGW(TAG, "weather now failed: len=%d host=%s body=%.120s", len, base, body);
        if (now_root) cJSON_Delete(now_root);
        free(body);
        return false;
    }
    const cJSON *now_obj = json_get(now_root, "now");
    if (!cJSON_IsObject(now_obj)) {
        ESP_LOGW(TAG, "weather now payload missing");
        cJSON_Delete(now_root);
        free(body);
        return false;
    }

    cal_weather_t temp;
    memset(&temp, 0, sizeof(temp));
    temp.valid = true;
    temp.temp = (int8_t)MAX(-99, MIN(99, json_int(now_obj, "temp", 0)));
    temp.feels_like = (int8_t)MAX(-99, MIN(99, json_int(now_obj, "feelsLike", temp.temp)));
    temp.humidity = (uint8_t)MAX(0, MIN(100, json_int(now_obj, "humidity", 0)));
    temp.wind_scale = (int8_t)MAX(0, MIN(17, json_int(now_obj, "windScale", 0)));
    temp.icon = (uint16_t)json_int(now_obj, "icon", 0);
    temp.updated = (uint32_t)time(NULL);
    /* The 4.2" page prints the condition and the wind next to the icon. */
    json_str(now_obj, "text", temp.text, sizeof(temp.text));
    json_str(now_obj, "windDir", temp.wind_dir, sizeof(temp.wind_dir));
    cJSON_Delete(now_root);

    snprintf(url, sizeof(url), "%s/v7/weather/3d?location=%s&lang=zh&key=%s",
             base, loc, cfg->weather_key);
    len = http_get(url, body, 4096);
    cJSON *day_root = len > 0 ? cJSON_Parse(body) : NULL;
    if (day_root && qweather_ok(day_root)) {
        const cJSON *daily = json_get(day_root, "daily");
        if (cJSON_IsArray(daily)) {
            copy_forecast(&temp, daily);
        }
    } else {
        ESP_LOGW(TAG, "weather 3d failed");
    }
    if (day_root) cJSON_Delete(day_root);
    free(body);

    s_wx_error[0] = '\0';
    s_wx = temp;
    wx_cache_t cache = {.magic = WX_CACHE_MAGIC, .wx = s_wx};
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_blob(nvs, NVS_WX_KEY, &cache, sizeof(cache));
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "weather: %dC %d%% icon=%u forecast=%u", s_wx.temp, s_wx.humidity,
             s_wx.icon, s_wx.forecast_count);
    return true;
}

static void load_weather_cache(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    wx_cache_t cache;
    size_t len = sizeof(cache);
    if (nvs_get_blob(nvs, NVS_WX_KEY, &cache, &len) == ESP_OK &&
        len == sizeof(cache) && cache.magic == WX_CACHE_MAGIC) {
        s_wx = cache.wx;
        ESP_LOGI(TAG, "weather cache: %dC icon=%u", s_wx.temp, s_wx.icon);
    }
    nvs_close(nvs);
}

/* ------------------------------------------------------------------ */
/* Rendering                                                           */
/* ------------------------------------------------------------------ */

static bool render_page(int mode)
{
    size_t plane = app_display_plane_bytes();
    if (!plane || !app_display_begin(plane * 2)) {
        return false;
    }
    uint8_t *buffer = app_display_buffer(NULL);
    if (!buffer) {
        app_display_abort();
        return false;
    }
    const app_config_t *cfg = app_config_get();
    uint16_t w = app_display_width();
    uint16_t h = app_display_height();
    uint8_t colors = app_display_colors();
    uint8_t *color_plane = colors >= 3 ? buffer + plane : NULL;

    if (mode == 0) {
        cal_page_opts_t opts = {
            .schedule = cfg->study_schedule,
            .countdown_label = cfg->countdown_label,
            .countdown_date = cfg->countdown_date,
            .mode = cfg->si_type,
            .weather_type = cfg->weather_type,
        };
        if (!color_plane) {
            memset(buffer + plane, 0, plane);
        }
        calendar_render_ex(buffer, color_plane, w, h, cfg->cal_rotate, local_wall_time(),
                           cfg->week_start, s_wx.valid ? &s_wx : NULL, &opts);
    } else {
        const char *l1 = mode == 1 ? "NO WIFI" : "NO TIME";
        const char *l2 = mode == 1 ? "CONNECT AP" : "CHECK WIFI";
        if (!color_plane) {
            memset(buffer + plane, 0, plane);
        }
        calendar_render_message(buffer, color_plane, w, h, cfg->cal_rotate,
                                l1, l2, "192.168.4.1");
    }

    if (!app_display_set_received(plane * 2) || !app_display_submit()) {
        app_display_abort();
        return false;
    }
    /* The calendar service owns the screen again: re-enable the nightly
     * 3:00 refresh that user-uploaded frames suppress. */
    app_display_set_user_content(false);
    return true;
}

/* ------------------------------------------------------------------ */
/* Service task                                                        */
/* ------------------------------------------------------------------ */

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    ESP_LOGI(TAG, "SNTP synced");
    s_sntp_done = true;
}

static void calendar_task(void *arg)
{
    (void)arg;
    apply_timezone();
    load_weather_cache();

    uint32_t wait_ticks = 0;
    uint32_t render_fails = 0;
    uint32_t sntp_settle = 0;
    /* The page on screen needs one more render once Wi-Fi + SNTP are ready:
     * either a NO WIFI / NO TIME placeholder, or a first page rendered with
     * the preserved (not yet re-synced) clock and therefore stale weather. */
    bool needs_upgrade = false;
    for (;;) {
        /* While a fresh refresh is pending the loop polls once a second
         * (Wi-Fi link and SNTP state); while waiting for an upgrade it polls
         * slower. With Wi-Fi off in battery day mode the task sleeps for 30 s
         * so the CPU can stay in light sleep. */
        bool wifi_on = wifi_portal_started();
        uint32_t timeout_ms = (s_pending && !needs_upgrade) ? 1000
                              : (wifi_on ? 5000 : 30000);
        xSemaphoreTake(s_wake, pdMS_TO_TICKS(timeout_ms));
        wifi_on = wifi_portal_started();

        if (s_force) {
            s_force = false;
            s_pending = true;
            s_force_fetch = true;
            needs_upgrade = false;
        }
        if (s_config_dirty) {
            s_config_dirty = false;
            apply_timezone();
            /* With the carousel on, the screen belongs to the slots: a
             * config save must not overwrite the current slide. */
            if (app_config_get()->calendar_boot && !slideshow_active()) {
                s_pending = true;
                s_force_fetch = true;
                needs_upgrade = false;
            }
        }

        bool sta = wifi_portal_sta_connected();

        if (sta && !s_sntp_started) {
            /* The sync callback must go through the config: esp_netif_sntp_init
             * installs its own internal callback and silently overwrites
             * anything set beforehand via esp_sntp_set_time_sync_notification_cb
             * (which left s_sntp_done stuck false and the page never upgraded
             * past the placeholder). */
            esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(SNTP_SERVER);
            sntp_cfg.sync_cb = sntp_sync_cb;
            if (esp_netif_sntp_init(&sntp_cfg) == ESP_OK) {
                s_sntp_started = true;
                ESP_LOGI(TAG, "SNTP started (%s)", SNTP_SERVER);
            }
        }

        if (s_pending) {
            bool do_render = false;
            bool fallback = false;
            bool user = s_user_refresh;
            if (!needs_upgrade) {
                if (!wifi_on) {
                    /* Battery day mode: Wi-Fi is off, use the cached
                     * time/weather. */
                    do_render = true;
                } else if (!sta) {
                    /* Wait for the STA link before falling back to cached
                     * data: routers can take 10-20 s to associate. A manual
                     * refresh from the app must not stall behind a router
                     * that is not there, so it only waits a few seconds. */
                    uint32_t limit = user ? 3 : 30;
                    if (wait_ticks++ >= limit) {
                        do_render = true;
                        fallback = !time_ready();
                    }
                } else if (!s_sntp_started) {
                    /* SNTP unreachable — bound the wait instead of hanging. */
                    uint32_t limit = user ? 5 : 60;
                    if (wait_ticks++ >= limit) {
                        do_render = true;
                        fallback = !time_ready();
                    }
                } else if (s_sntp_done && ++sntp_settle >= (user ? 2 : 10)) {
                    /* Render only after SNTP has synced AND the radio stack
                     * has settled (~10 s): a panel refresh racing the
                     * connection setup and the first SNTP exchange drags the
                     * 3.3 V rail and wedges some 4.2" panels. A manual
                     * refresh uses a shorter settle so the screen responds. */
                    do_render = true;
                } else if (!s_sntp_done && wait_ticks++ >= (user ? 8 : 90)) {
                    /* SNTP started but never answered: fall back to the RTC
                     * estimate / cached weather, otherwise a manual refresh
                     * would wait forever with no visible reaction. */
                    do_render = true;
                    fallback = !time_ready();
                }
            } else {
                /* A placeholder (or a page rendered before SNTP finished) is
                 * on screen: upgrade to the fresh page once the link and the
                 * time are up and the radio has settled, without requiring a
                 * manual refresh from the web UI. */
                if (sta && s_sntp_done && ++sntp_settle >= 10) {
                    do_render = true;
                }
            }

            if (do_render && app_display_busy()) {
                /* The panel is mid-refresh (up to ~20 s on a 4.2" panel) and
                 * holds the buffer lock until it finishes. Wait quietly
                 * instead of burning the five retry attempts on a busy
                 * screen, which would give up before the panel is even done
                 * and leave the placeholder stuck forever. */
                vTaskDelay(pdMS_TO_TICKS(2000));
            } else if (do_render) {
                s_user_refresh = false;
                bool rendered;
                if (!time_ready()) {
                    rendered = render_page(s_show_no_wifi_hint ? 1 : 2);
                    fallback = true;
                } else {
                    /* Skip the HTTPS fetch while the screen buffer is locked by
                     * a BLE/HTTP image transfer: the TLS handshake would compete
                     * for heap and make the ongoing transfer fail. */
                    /* The fetch must also wait for SNTP to finish: a clock step
                     * in the middle of the TLS handshake breaks the x509
                     * certificate verification (PSA_INVALID_SIGNATURE). */
                    if (sta && s_sntp_done && has_weather_config() && !app_display_busy() &&
                        (s_force_fetch || !s_wx.valid ||
                         (uint32_t)time(NULL) > s_wx.updated + 12 * 3600)) {
                        fetch_weather(s_force_fetch);
                    }
                    rendered = render_page(0);
                    fallback = false;
                }

                if (rendered) {
                    render_fails = 0;
                    /* A placeholder always waits for the real page; a real
                     * page rendered before SNTP finished waits for one more
                     * render with the synced clock and fresh weather. But a
                     * real page rendered while the STA link is down is final:
                     * no link means no SNTP and no weather, so waiting would
                     * only stall the 3:00 deep-sleep schedule. */
                    needs_upgrade = fallback ||
                                    (!s_sntp_done && wifi_portal_sta_connected());
                    s_pending = needs_upgrade;
                    /* Keep the force-fetch flag across an intermediate render
                     * (placeholder, or a page drawn before SNTP finished):
                     * the upgraded page must still pull fresh weather even
                     * inside the 12 h cache window. Cleared only on the
                     * final render. */
                    if (!needs_upgrade) {
                        s_force_fetch = false;
                    }
                    wait_ticks = 0;
                    if (s_done) {
                        xSemaphoreGive(s_done);
                    }
                } else if (++render_fails >= 5) {
                    /* Give up after ~10 s of retries so the daily refresh never
                     * blocks the deep-sleep schedule; the screen simply keeps
                     * its previous content until the next wake. */
                    ESP_LOGE(TAG, "render failed %u times, giving up",
                             (unsigned)render_fails);
                    render_fails = 0;
                    needs_upgrade = false;
                    s_pending = false;
                    s_force_fetch = false;
                    wait_ticks = 0;
                    if (s_done) {
                        xSemaphoreGive(s_done);
                    }
                } else {
                    ESP_LOGW(TAG, "render failed (%u), retrying",
                             (unsigned)render_fails);
                    vTaskDelay(pdMS_TO_TICKS(2000));
                }
            }
        }
    }
}

esp_err_t calendar_service_start_with_mode(bool render_on_boot,
                                           bool show_no_wifi_hint)
{
    if (s_task_created) {
        if (render_on_boot) {
            calendar_service_refresh();
        }
        return ESP_OK;
    }

    s_show_no_wifi_hint = show_no_wifi_hint;
    s_pending = render_on_boot;
    s_force_fetch = render_on_boot;

    s_wake = xSemaphoreCreateBinary();
    s_done = xSemaphoreCreateBinary();
    if (!s_wake || !s_done) {
        return ESP_ERR_NO_MEM;
    }

    /* 12 KB was too tight: once the STA link actually comes up, newlib's TZ
     * handling (setenv/localtime) plus the HTTPS weather fetch overflowed the
     * stack ("Stack protection fault" in task "calendar"). 16 KB leaves room
     * for the TLS handshake without eating the heap the handshake itself needs
     * (a 400x300 panel already keeps a 30 KB frame buffer). */
    if (xTaskCreate(calendar_task, "calendar", 16384, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_task_created = true;
    return ESP_OK;
}

esp_err_t calendar_service_start(void)
{
    return calendar_service_start_with_mode(true, true);
}

bool calendar_service_wait_done(uint32_t timeout_ms)
{
    if (!s_done) {
        return false;
    }
    return xSemaphoreTake(s_done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

bool calendar_service_time_synced(void)
{
    return s_sntp_done;
}

void calendar_service_refresh(void)
{
    s_user_refresh = true;
    s_force = true;
    if (s_wake) {
        xSemaphoreGive(s_wake);
    }
}

void calendar_service_config_changed(void)
{
    apply_timezone();
    s_config_dirty = true;
    if (s_wake) {
        xSemaphoreGive(s_wake);
    }
}

void calendar_service_info_json(cJSON *root)
{
    if (!root) {
        return;
    }
    const app_config_t *cfg = app_config_get();
    cJSON *cal = cJSON_AddObjectToObject(root, "calendar");
    if (!cal) {
        return;
    }
    cJSON_AddBoolToObject(cal, "boot_enabled", cfg->calendar_boot != 0);
    cJSON_AddBoolToObject(cal, "time_synced", time_ready());
    cJSON_AddBoolToObject(cal, "sta_connected", wifi_portal_sta_connected());
    cJSON_AddBoolToObject(cal, "weather_valid", s_wx.valid);
    if (s_wx.valid) {
        cJSON_AddNumberToObject(cal, "temp", s_wx.temp);
        cJSON_AddNumberToObject(cal, "humidity", s_wx.humidity);
        cJSON_AddNumberToObject(cal, "icon", s_wx.icon);
        cJSON_AddNumberToObject(cal, "updated", s_wx.updated);
        cJSON_AddNumberToObject(cal, "forecast_count", s_wx.forecast_count);
    }

    /* Full snapshot for the web UI: the browser page is often opened from the
     * device's own AP (no internet), so it cannot call QWeather itself. */
    cJSON *wx = cJSON_AddObjectToObject(root, "weather");
    if (!wx) {
        return;
    }
    cJSON_AddBoolToObject(wx, "valid", s_wx.valid);
    cJSON_AddNumberToObject(wx, "updated", s_wx.updated);
    cJSON_AddStringToObject(wx, "city", cfg->weather_city);
    if (s_wx_error[0] != '\0') {
        cJSON_AddStringToObject(wx, "error", s_wx_error);
    }
    if (!s_wx.valid) {
        return;
    }
    cJSON *now = cJSON_AddObjectToObject(wx, "now");
    if (now) {
        cJSON_AddStringToObject(now, "text", s_wx.text);
        cJSON_AddNumberToObject(now, "temp", s_wx.temp);
        cJSON_AddNumberToObject(now, "feelsLike", s_wx.feels_like);
        cJSON_AddNumberToObject(now, "humidity", s_wx.humidity);
        cJSON_AddStringToObject(now, "windDir", s_wx.wind_dir);
        cJSON_AddNumberToObject(now, "windScale", s_wx.wind_scale);
        cJSON_AddNumberToObject(now, "icon", s_wx.icon);
    }
    cJSON *days = cJSON_AddArrayToObject(wx, "daily");
    for (int i = 0; days && i < s_wx.forecast_count && i < 3; i++) {
        cJSON *day = cJSON_CreateObject();
        if (!day) {
            break;
        }
        cJSON_AddStringToObject(day, "textDay", s_wx.text_day[i]);
        cJSON_AddNumberToObject(day, "tempMin", s_wx.low[i]);
        cJSON_AddNumberToObject(day, "tempMax", s_wx.high[i]);
        cJSON_AddNumberToObject(day, "humidity", s_wx.humidity_day[i]);
        cJSON_AddStringToObject(day, "windDirDay", s_wx.wind_dir_day[i]);
        cJSON_AddNumberToObject(day, "windScaleDay", s_wx.wind_scale_day[i]);
        cJSON_AddNumberToObject(day, "iconDay", s_wx.icons[i]);
        cJSON_AddItemToArray(days, day);
    }
}
