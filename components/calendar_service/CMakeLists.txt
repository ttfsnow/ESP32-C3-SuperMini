idf_component_register(
    SRCS "calendar_service.c"
    INCLUDE_DIRS "include"
    REQUIRES app_core calendar wifi_portal json nvs_flash esp_http_client esp_netif mbedtls slideshow
)
