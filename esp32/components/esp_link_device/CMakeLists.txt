idf_component_register(
    SRCS "esp_link_device.c" "esp_link_spi.c" "esp_link_bt.c" "bt_app_core.c" "esp_link_ir.c" "esp_link_sd.c" "esp_link_sd_fat.c" "esp_link_wifi.c" "esp_link_names.c" "esp_link_http.c" "esp_link_cart.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_link_proto driver esp_hw_support soc esp_rom bt nvs_flash
             fatfs vfs esp_wifi esp_netif esp_event esp_http_server
    EMBED_FILES "web/index.html"
)

# Retired IR path (see esp_link_ir.h). The build FAILS on purpose if its pins
# still collide with the cart port:
#   idf.py -DESP_LINK_IR_ENABLE=1 build
if(DEFINED ESP_LINK_IR_ENABLE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_LINK_IR_ENABLE=${ESP_LINK_IR_ENABLE})
endif()

# Cart data-line topology (docs/cart-dumping.md F1). 1 = split MISO on GPIO39
# (default), 0 = the shared-wire board, which needs the series resistor:
#   idf.py -DCART_SPLIT_MISO=0 build
if(DEFINED CART_SPLIT_MISO)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CART_SPLIT_MISO=${CART_SPLIT_MISO})
endif()

# The real v6 board's GBA rail split (docs/cart-dumping.md 7.6). Moves the cart
# pins AND the fat-pipe CS (GPIO27 -> GPIO38), so it is a property of the image:
#   idf.py -DCART_RAIL_SPLIT=1 build
# The RP2350 build reads this back out of the CMakeCache and refuses to embed an
# image whose value disagrees with board_rev.h BOARD_CART_RAIL_SPLIT.
if(DEFINED CART_RAIL_SPLIT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CART_RAIL_SPLIT=${CART_RAIL_SPLIT})
endif()
