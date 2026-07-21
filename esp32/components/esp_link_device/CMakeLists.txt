idf_component_register(
    SRCS "esp_link_device.c" "esp_link_spi.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_link_proto driver esp_hw_support soc esp_rom
)
