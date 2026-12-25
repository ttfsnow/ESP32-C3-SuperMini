idf_component_register(
    SRCS "app_config.c" "app_display.c"
    INCLUDE_DIRS "include"
    REQUIRES epd nvs_flash json esp_hw_support
)
