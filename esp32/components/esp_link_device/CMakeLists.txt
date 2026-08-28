idf_component_register(
    SRCS "esp_link_device.c" "esp_link_spi.c" "esp_link_bt.c" "bt_app_core.c" "esp_link_ir.c" "esp_link_sd.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_link_proto driver esp_hw_support soc esp_rom bt nvs_flash
)
