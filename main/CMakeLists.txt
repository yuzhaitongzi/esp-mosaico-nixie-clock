idf_component_register(SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES app_config app_display app_nixie esp-gsp esp_iris
             esp_mosaico_app_recovery esp_mosaico_gsp_bundle
             esp_mosaico_gsp_iris mbedtls nvs_flash)
