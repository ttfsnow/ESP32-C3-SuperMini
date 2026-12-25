#include "app_core.h"
#include "esp_log.h"
#include "esp_system.h"
#include "power_manager.h"

static const char *TAG = "main";

void app_main(void)
{
    ESP_LOGI(TAG, "ESP32-C3 e-paper firmware %s, reset_reason=%d",
             APP_VERSION, (int)esp_reset_reason());

    ESP_ERROR_CHECK(app_config_init());
    ESP_ERROR_CHECK(app_display_init());

    /* Battery duty cycle: setup window, daily refresh, deep sleep and the
     * day-time BLE mode all live in power_manager. */
    power_manager_start();
}
