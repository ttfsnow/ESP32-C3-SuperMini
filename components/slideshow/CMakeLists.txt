idf_component_register(
    SRCS "slideshow.c"
    INCLUDE_DIRS "include"
    REQUIRES app_core spi_flash json esp_hw_support
)
