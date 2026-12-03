# esp_link_proto exposes the repo root, where esp_link_version.h sets the
# firmware version (see ../CMakeLists.txt).
idf_component_register(SRCS "esp_link_main.c"
                       REQUIRES esp_link_device esp_link_proto)

# Isolate SD-bus contention: build a slave-OFF image with
#   idf.py -DESP_LINK_SPI_SLAVE_ENABLE=0 build
if(DEFINED ESP_LINK_SPI_SLAVE_ENABLE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_LINK_SPI_SLAVE_ENABLE=${ESP_LINK_SPI_SLAVE_ENABLE})
endif()

# Phase 0: start the BT A2DP source at boot with
#   idf.py -DESP_LINK_BT_ENABLE=1 build
if(DEFINED ESP_LINK_BT_ENABLE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_LINK_BT_ENABLE=${ESP_LINK_BT_ENABLE})
endif()
