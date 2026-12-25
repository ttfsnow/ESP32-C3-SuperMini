#include "app_core.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "config";
static const char *NVS_NAMESPACE = "epd";
static const char *NVS_KEY = "cfg";

static app_config_t s_cfg;
static char s_device_id[5];
static char s_device_name[40];

static void set_defaults(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.magic = APP_CONFIG_MAGIC;
    s_cfg.version = APP_CONFIG_VERSION;
    s_cfg.panel_id = CONFIG_EPD_DEFAULT_PANEL_ID;
    s_cfg.color_invert = APP_COLOR_INVERT_AUTO;
    s_cfg.auto_sleep = 1;
    s_cfg.calendar_boot = 1;
    s_cfg.week_start = 1;
    s_cfg.cal_rotate = 0;
    s_cfg.tz_hours = 8;
    snprintf(s_cfg.ap_password, sizeof(s_cfg.ap_password), "%s", "12345678");
    snprintf(s_cfg.ap_ssid, sizeof(s_cfg.ap_ssid), "%s%s",
             CONFIG_APP_AP_SSID_PREFIX, s_device_id);
    /* weather_host stays empty: QWeather retired the public devapi host and
     * each account must configure its dedicated API Host. */
    s_cfg.ble_day_start = 8;
    s_cfg.ble_day_end = 23;
    s_cfg.slideshow_enable = 0;
    s_cfg.slideshow_interval_min = 30;
}

static bool validate_config(app_config_t *cfg)
{
    if (cfg->magic != APP_CONFIG_MAGIC) {
        return false;
    }
    if (cfg->version == APP_CONFIG_VERSION_LEGACY) {
        /* v1 blob has no calendar fields; fill them with defaults. */
        cfg->calendar_boot = 1;
        cfg->week_start = 1;
        cfg->cal_rotate = 0;
        cfg->tz_hours = 8;
        cfg->version = APP_CONFIG_VERSION;
    } else if (cfg->version == APP_CONFIG_VERSION_V2) {
        /* v2 has the calendar/weather fields but no custom API host. */
        cfg->version = APP_CONFIG_VERSION;
    } else if (cfg->version == APP_CONFIG_VERSION_V3) {
        /* v3 lacks the J-Calendar schedule / countdown fields; the zero filled
         * tail of the loaded blob already gives them sane defaults. */
        cfg->version = APP_CONFIG_VERSION;
    } else if (cfg->version == APP_CONFIG_VERSION_V4) {
        /* v4 has a single STA network; the extra fallback slots live at the end
         * of the struct, so a v4 blob zero-fills them. */
        cfg->version = APP_CONFIG_VERSION;
    } else if (cfg->version == APP_CONFIG_VERSION_V5) {
        /* v5 has no BLE window; upgraded devices keep BLE on all day. */
        cfg->ble_day_start = 8;
        cfg->ble_day_end = 23;
        cfg->version = APP_CONFIG_VERSION;
    } else if (cfg->version == APP_CONFIG_VERSION_V6) {
        /* v6 has no slideshow fields; the zero-filled tail gives
         * slideshow_enable = 0 (off), but the interval needs its default. */
        cfg->slideshow_interval_min = 30;
        cfg->version = APP_CONFIG_VERSION;
    } else if (cfg->version != APP_CONFIG_VERSION) {
        return false;
    }
    if (cfg->panel_id >= EPD_PANEL_COUNT) {
        cfg->panel_id = CONFIG_EPD_DEFAULT_PANEL_ID;
    }
    if (cfg->color_invert != 0 && cfg->color_invert != 1 &&
        cfg->color_invert != APP_COLOR_INVERT_AUTO) {
        cfg->color_invert = APP_COLOR_INVERT_AUTO;
    }
    if (cfg->calendar_boot > 1) {
        cfg->calendar_boot = 1;
    }
    if (cfg->week_start > 1) {
        cfg->week_start = 1;
    }
    if (cfg->cal_rotate > 3) {
        cfg->cal_rotate = 0;
    }
    if (cfg->tz_hours < -12 || cfg->tz_hours > 14) {
        cfg->tz_hours = 8;
    }
    if (cfg->ble_day_start > 23 || cfg->ble_day_end > 23) {
        cfg->ble_day_start = 0;
        cfg->ble_day_end = 0;
    }
    if (cfg->slideshow_enable > 1) {
        cfg->slideshow_enable = 0;
    }
    if (cfg->slideshow_interval_min < 30 || cfg->slideshow_interval_min > 1440) {
        cfg->slideshow_interval_min = 30;
    }
    if (cfg->si_type > 1) {
        cfg->si_type = 0;
    }
    if (cfg->weather_type > 1) {
        cfg->weather_type = 0;
    }
    cfg->countdown_label[sizeof(cfg->countdown_label) - 1] = '\0';
    cfg->countdown_date[sizeof(cfg->countdown_date) - 1] = '\0';
    cfg->study_schedule[sizeof(cfg->study_schedule) - 1] = '\0';
    cfg->ap_ssid[sizeof(cfg->ap_ssid) - 1] = '\0';
    cfg->ap_password[sizeof(cfg->ap_password) - 1] = '\0';
    cfg->sta_ssid[sizeof(cfg->sta_ssid) - 1] = '\0';
    cfg->sta_password[sizeof(cfg->sta_password) - 1] = '\0';
    for (int i = 0; i < APP_STA_MAX - 1; i++) {
        cfg->sta_extra_ssid[i][sizeof(cfg->sta_extra_ssid[i]) - 1] = '\0';
        cfg->sta_extra_password[i][sizeof(cfg->sta_extra_password[i]) - 1] = '\0';
    }
    cfg->weather_key[sizeof(cfg->weather_key) - 1] = '\0';
    cfg->weather_city[sizeof(cfg->weather_city) - 1] = '\0';
    cfg->weather_host[sizeof(cfg->weather_host) - 1] = '\0';
    if (cfg->ap_ssid[0] == '\0') {
        snprintf(cfg->ap_ssid, sizeof(cfg->ap_ssid), "%s%s",
                 CONFIG_APP_AP_SSID_PREFIX, s_device_id);
    }
    return true;
}

esp_err_t app_config_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* This wipes the whole NVS partition (user config included), so it must
         * never happen silently. */
        ESP_LOGW(TAG, "NVS needs re-init (%s), erasing stored config!",
                 esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_device_id, sizeof(s_device_id), "%02X%02X", mac[4], mac[5]);
    snprintf(s_device_name, sizeof(s_device_name), "%s%s",
             CONFIG_APP_AP_SSID_PREFIX, s_device_id);

    set_defaults();

    bool migrated = false;
    nvs_handle_t nvs;
    err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        app_config_t stored;
        memset(&stored, 0, sizeof(stored));
        size_t len = sizeof(stored);
        esp_err_t rd = nvs_get_blob(nvs, NVS_KEY, &stored, &len);
        if (rd == ESP_OK && len <= sizeof(stored)) {
            bool len_ok = stored.version >= APP_CONFIG_VERSION_LEGACY &&
                          stored.version <= APP_CONFIG_VERSION;
            if (len_ok && validate_config(&stored)) {
                migrated = (len != sizeof(app_config_t) ||
                            stored.version != APP_CONFIG_VERSION);
                s_cfg = stored;
                ESP_LOGI(TAG, "config loaded: version=%u len=%u", stored.version,
                         (unsigned)len);
            } else {
                ESP_LOGW(TAG, "stored config rejected: version=%u len=%u, using defaults",
                         stored.version, (unsigned)len);
            }
        } else {
            ESP_LOGW(TAG, "stored config unreadable (%s, len=%u), using defaults",
                     esp_err_to_name(rd), (unsigned)len);
        }
        nvs_close(nvs);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }

    if (migrated) {
        ESP_LOGI(TAG, "migrated config to v%d", APP_CONFIG_VERSION);
        app_config_save();
    }

    ESP_LOGI(TAG, "device=%s panel=%u ap_ssid=%s", s_device_name,
             s_cfg.panel_id, s_cfg.ap_ssid);
    return ESP_OK;
}

const app_config_t *app_config_get(void)
{
    return &s_cfg;
}

const char *app_config_sta_ssid(uint8_t slot)
{
    if (slot == 0) {
        return s_cfg.sta_ssid;
    }
    if (slot < APP_STA_MAX) {
        return s_cfg.sta_extra_ssid[slot - 1];
    }
    return "";
}

const char *app_config_sta_password(uint8_t slot)
{
    if (slot == 0) {
        return s_cfg.sta_password;
    }
    if (slot < APP_STA_MAX) {
        return s_cfg.sta_extra_password[slot - 1];
    }
    return "";
}

uint8_t app_config_sta_count(void)
{
    uint8_t count = 0;
    for (uint8_t i = 0; i < APP_STA_MAX; i++) {
        if (app_config_sta_ssid(i)[0] != '\0') {
            count++;
        }
    }
    return count;
}

esp_err_t app_config_save(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(nvs, NVS_KEY, &s_cfg, sizeof(s_cfg));
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save config: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "config saved (%u bytes)", (unsigned)sizeof(s_cfg));
    }
    return err;
}

const char *app_device_id(void)
{
    return s_device_id;
}

const char *app_device_name(void)
{
    return s_device_name;
}

static void copy_string(char *dst, size_t dst_len, const cJSON *item)
{
    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(dst, dst_len, "%s", item->valuestring);
    }
}

/* "sta_list": [{"ssid": "...", "password": "..."}, ...] overrides every slot.
 * An entry with an empty ssid clears that slot; an empty/missing password keeps
 * the stored one, so the UI never has to echo passwords back. */
static void apply_sta_list(const cJSON *list)
{
    if (!cJSON_IsArray(list)) {
        return;
    }
    int slot = 0;
    const cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, list) {
        if (slot >= APP_STA_MAX) {
            break;
        }
        char *dst_ssid = slot == 0 ? s_cfg.sta_ssid : s_cfg.sta_extra_ssid[slot - 1];
        char *dst_pass = slot == 0 ? s_cfg.sta_password : s_cfg.sta_extra_password[slot - 1];
        size_t ssid_len = slot == 0 ? sizeof(s_cfg.sta_ssid)
                                    : sizeof(s_cfg.sta_extra_ssid[0]);
        size_t pass_len = slot == 0 ? sizeof(s_cfg.sta_password)
                                    : sizeof(s_cfg.sta_extra_password[0]);
        const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(entry, "ssid");
        const cJSON *pass = cJSON_GetObjectItemCaseSensitive(entry, "password");
        const char *ssid_text = cJSON_IsString(ssid) ? ssid->valuestring : "";
        if (!ssid_text || ssid_text[0] == '\0') {
            dst_ssid[0] = '\0';
            dst_pass[0] = '\0';
        } else {
            snprintf(dst_ssid, ssid_len, "%s", ssid_text);
            if (cJSON_IsString(pass) && pass->valuestring && pass->valuestring[0]) {
                snprintf(dst_pass, pass_len, "%s", pass->valuestring);
            }
        }
        slot++;
    }
    /* Slots past the end of the list are dropped. */
    for (; slot < APP_STA_MAX; slot++) {
        if (slot == 0) {
            s_cfg.sta_ssid[0] = '\0';
            s_cfg.sta_password[0] = '\0';
        } else {
            s_cfg.sta_extra_ssid[slot - 1][0] = '\0';
            s_cfg.sta_extra_password[slot - 1][0] = '\0';
        }
    }
}

static bool json_bool(const cJSON *item, bool *out)
{
    if (cJSON_IsBool(item)) {
        *out = cJSON_IsTrue(item);
        return true;
    }
    if (cJSON_IsNumber(item)) {
        *out = item->valueint != 0;
        return true;
    }
    return false;
}

esp_err_t app_config_apply_json(const cJSON *root, bool *reboot_required)
{
    if (!root || !cJSON_IsObject(root)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (reboot_required) {
        *reboot_required = false;
    }

    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "panel_id");
    if (cJSON_IsNumber(item)) {
        int id = item->valueint;
        if (id >= 0 && id < EPD_PANEL_COUNT && s_cfg.panel_id != (uint8_t)id) {
            s_cfg.panel_id = (uint8_t)id;
            if (reboot_required) {
                *reboot_required = true;
            }
        }
    }

    item = cJSON_GetObjectItemCaseSensitive(root, "color_invert");
    if (cJSON_IsString(item) && item->valuestring &&
        strcmp(item->valuestring, "auto") == 0) {
        s_cfg.color_invert = APP_COLOR_INVERT_AUTO;
    } else if (cJSON_IsNumber(item)) {
        int value = item->valueint;
        if (value == 0 || value == 1 || value == APP_COLOR_INVERT_AUTO) {
            s_cfg.color_invert = (uint8_t)value;
        }
    } else if (cJSON_IsBool(item)) {
        s_cfg.color_invert = cJSON_IsTrue(item) ? 1 : 0;
    }

    item = cJSON_GetObjectItemCaseSensitive(root, "auto_sleep");
    bool flag;
    if (json_bool(item, &flag)) {
        s_cfg.auto_sleep = flag ? 1 : 0;
    }

    copy_string(s_cfg.ap_ssid, sizeof(s_cfg.ap_ssid),
                cJSON_GetObjectItemCaseSensitive(root, "ap_ssid"));
    copy_string(s_cfg.ap_password, sizeof(s_cfg.ap_password),
                cJSON_GetObjectItemCaseSensitive(root, "ap_password"));
    copy_string(s_cfg.sta_ssid, sizeof(s_cfg.sta_ssid),
                cJSON_GetObjectItemCaseSensitive(root, "sta_ssid"));
    copy_string(s_cfg.sta_password, sizeof(s_cfg.sta_password),
                cJSON_GetObjectItemCaseSensitive(root, "sta_password"));
    apply_sta_list(cJSON_GetObjectItemCaseSensitive(root, "sta_list"));

    item = cJSON_GetObjectItemCaseSensitive(root, "calendar_boot");
    if (json_bool(item, &flag)) {
        s_cfg.calendar_boot = flag ? 1 : 0;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "week_start");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= 1) {
        s_cfg.week_start = (uint8_t)item->valueint;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "cal_rotate");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= 3) {
        s_cfg.cal_rotate = (uint8_t)item->valueint;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "tz_hours");
    if (cJSON_IsNumber(item) && item->valueint >= -12 && item->valueint <= 14) {
        s_cfg.tz_hours = (int8_t)item->valueint;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "ble_day_start");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= 23) {
        s_cfg.ble_day_start = (uint8_t)item->valueint;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "ble_day_end");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= 23) {
        s_cfg.ble_day_end = (uint8_t)item->valueint;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "slideshow_enable");
    if (json_bool(item, &flag)) {
        s_cfg.slideshow_enable = flag ? 1 : 0;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "slideshow_interval_min");
    if (cJSON_IsNumber(item) && item->valueint >= 30 && item->valueint <= 1440) {
        s_cfg.slideshow_interval_min = (uint16_t)item->valueint;
    }
    copy_string(s_cfg.weather_key, sizeof(s_cfg.weather_key),
                cJSON_GetObjectItemCaseSensitive(root, "weather_key"));
    copy_string(s_cfg.weather_city, sizeof(s_cfg.weather_city),
                cJSON_GetObjectItemCaseSensitive(root, "weather_city"));
    copy_string(s_cfg.weather_host, sizeof(s_cfg.weather_host),
                cJSON_GetObjectItemCaseSensitive(root, "weather_host"));

    item = cJSON_GetObjectItemCaseSensitive(root, "si_type");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= 1) {
        s_cfg.si_type = (uint8_t)item->valueint;
    }
    item = cJSON_GetObjectItemCaseSensitive(root, "weather_type");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= 1) {
        s_cfg.weather_type = (uint8_t)item->valueint;
    }
    copy_string(s_cfg.countdown_label, sizeof(s_cfg.countdown_label),
                cJSON_GetObjectItemCaseSensitive(root, "countdown_label"));
    copy_string(s_cfg.countdown_date, sizeof(s_cfg.countdown_date),
                cJSON_GetObjectItemCaseSensitive(root, "countdown_date"));
    copy_string(s_cfg.study_schedule, sizeof(s_cfg.study_schedule),
                cJSON_GetObjectItemCaseSensitive(root, "study_schedule"));

    /* Legacy keys s/ss/p from earlier config versions. */
    copy_string(s_cfg.ap_ssid, sizeof(s_cfg.ap_ssid),
                cJSON_GetObjectItemCaseSensitive(root, "s"));
    copy_string(s_cfg.sta_ssid, sizeof(s_cfg.sta_ssid),
                cJSON_GetObjectItemCaseSensitive(root, "ss"));
    item = cJSON_GetObjectItemCaseSensitive(root, "p");
    if (cJSON_IsString(item) && item->valuestring) {
        if (cJSON_HasObjectItem(root, "s")) {
            snprintf(s_cfg.ap_password, sizeof(s_cfg.ap_password), "%s",
                     item->valuestring);
        } else {
            snprintf(s_cfg.sta_password, sizeof(s_cfg.sta_password), "%s",
                     item->valuestring);
        }
    }

    if (!validate_config(&s_cfg)) {
        return ESP_ERR_INVALID_STATE;
    }
    return app_config_save();
}

cJSON *app_config_to_json(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    cJSON_AddNumberToObject(root, "panel_id", s_cfg.panel_id);
    cJSON_AddNumberToObject(root, "color_invert", s_cfg.color_invert);
    cJSON_AddBoolToObject(root, "auto_sleep", s_cfg.auto_sleep != 0);
    cJSON_AddStringToObject(root, "ap_ssid", s_cfg.ap_ssid);
    cJSON_AddStringToObject(root, "ap_password", s_cfg.ap_password);
    cJSON_AddStringToObject(root, "sta_ssid", s_cfg.sta_ssid);
    cJSON_AddBoolToObject(root, "sta_password_set", s_cfg.sta_password[0] != '\0');
    cJSON *sta_list = cJSON_AddArrayToObject(root, "sta_list");
    for (uint8_t i = 0; sta_list && i < APP_STA_MAX; i++) {
        const char *ssid = app_config_sta_ssid(i);
        if (!ssid || ssid[0] == '\0') {
            continue;
        }
        cJSON *entry = cJSON_CreateObject();
        if (!entry) {
            break;
        }
        cJSON_AddStringToObject(entry, "ssid", ssid);
        cJSON_AddBoolToObject(entry, "password_set", app_config_sta_password(i)[0] != '\0');
        cJSON_AddItemToArray(sta_list, entry);
    }
    cJSON_AddBoolToObject(root, "calendar_boot", s_cfg.calendar_boot != 0);
    cJSON_AddNumberToObject(root, "week_start", s_cfg.week_start);
    cJSON_AddNumberToObject(root, "cal_rotate", s_cfg.cal_rotate);
    cJSON_AddNumberToObject(root, "tz_hours", s_cfg.tz_hours);
    cJSON_AddNumberToObject(root, "ble_day_start", s_cfg.ble_day_start);
    cJSON_AddNumberToObject(root, "ble_day_end", s_cfg.ble_day_end);
    cJSON_AddBoolToObject(root, "slideshow_enable", s_cfg.slideshow_enable != 0);
    cJSON_AddNumberToObject(root, "slideshow_interval_min", s_cfg.slideshow_interval_min);
    cJSON_AddStringToObject(root, "weather_key", s_cfg.weather_key);
    cJSON_AddStringToObject(root, "weather_city", s_cfg.weather_city);
    cJSON_AddStringToObject(root, "weather_host", s_cfg.weather_host);
    cJSON_AddNumberToObject(root, "si_type", s_cfg.si_type);
    cJSON_AddNumberToObject(root, "weather_type", s_cfg.weather_type);
    cJSON_AddStringToObject(root, "countdown_label", s_cfg.countdown_label);
    cJSON_AddStringToObject(root, "countdown_date", s_cfg.countdown_date);
    cJSON_AddStringToObject(root, "study_schedule", s_cfg.study_schedule);
    return root;
}

bool app_color_invert_effective(void)
{
    const epd_panel_info_t *panel = epd_panel_get(s_cfg.panel_id);
    if (!panel) {
        return false;
    }
    if (panel->colors < 3) {
        return false;
    }
    if (s_cfg.color_invert == APP_COLOR_INVERT_AUTO) {
        return panel->color_invert_default;
    }
    return s_cfg.color_invert != 0;
}
