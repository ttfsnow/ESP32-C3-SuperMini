idf_component_register(
    SRCS "power_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES app_core wifi_portal ble_link calendar_service slideshow esp_pm esp_hw_support esp_timer esp_system freertos
)
