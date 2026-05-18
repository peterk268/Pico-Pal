idf_component_register(SRCS "esp_link_main.c"
                       REQUIRES esp_link_device)

# Optional version override:  idf.py -DESP_LINK_FW_MINOR=2 build
if(DEFINED ESP_LINK_FW_MAJOR)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_LINK_FW_MAJOR=${ESP_LINK_FW_MAJOR})
endif()
if(DEFINED ESP_LINK_FW_MINOR)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP_LINK_FW_MINOR=${ESP_LINK_FW_MINOR})
endif()
