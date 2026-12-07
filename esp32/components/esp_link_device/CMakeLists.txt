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
# pins AND the fat-pipe CS (GPIO27 -> GPIO38), so it is a property of the image.
# It is NOT an idf.py flag: it comes from board_rev.h BOARD_CART_RAIL_SPLIT, the
# header the RP2350 build uses, so the two halves cannot be built for different
# boards. board_rev.h is run through this build's own preprocessor, so its
# BOARD_REV_6 / BOARD_V6_MOCKUP logic is evaluated exactly as the RP2350 sees
# it. (Code after idf_component_register only runs in the real configure pass,
# where CMAKE_C_COMPILER is set; the early requirements pass returns before it.)
# PUBLIC, so main/ -- which includes esp_link_spi.h for the fat-pipe CS -- gets
# the same value. Cached as ESP_LINK_CART_RAIL_SPLIT, where the RP2350 build
# reads back which board the image was built for.
set(_board_rev_h "${CMAKE_CURRENT_LIST_DIR}/../../../board_rev.h")
execute_process(
    COMMAND ${CMAKE_C_COMPILER} -E -dM -x c "${_board_rev_h}"
    OUTPUT_VARIABLE _board_macros
    ERROR_VARIABLE _board_err
    RESULT_VARIABLE _board_rc)
if(NOT _board_rc EQUAL 0)
    message(FATAL_ERROR "board_rev.h did not preprocess:\n${_board_err}")
endif()
if(NOT _board_macros MATCHES "#define BOARD_CART_RAIL_SPLIT ([01])\n")
    message(FATAL_ERROR "board_rev.h: BOARD_CART_RAIL_SPLIT did not come out as a plain 0 or 1")
endif()
set(ESP_LINK_CART_RAIL_SPLIT ${CMAKE_MATCH_1} CACHE INTERNAL
    "board_rev.h BOARD_CART_RAIL_SPLIT this image is built for")
target_compile_definitions(${COMPONENT_LIB} PUBLIC CART_RAIL_SPLIT=${ESP_LINK_CART_RAIL_SPLIT})
message(STATUS "esp-link: board_rev.h -> CART_RAIL_SPLIT=${ESP_LINK_CART_RAIL_SPLIT}")
