idf_component_register(
    SRCS "ble_link.c"
    INCLUDE_DIRS "include"
    REQUIRES app_core wifi_portal bt json calendar_service slideshow
)
