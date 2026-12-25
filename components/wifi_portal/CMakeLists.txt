idf_component_register(
    SRCS "wifi_portal.c"
    INCLUDE_DIRS "include"
    REQUIRES app_core web_assets esp_wifi esp_netif esp_http_server esp_event json esp_timer esp_system slideshow
)
