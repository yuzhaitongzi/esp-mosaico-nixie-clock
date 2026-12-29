idf_component_register(SRCS "app_nixie.c" "nixie_renderer.c" "app_haptics.c" "app_imu_shake.c" "app_wifi_time.c"
    INCLUDE_DIRS "include"
    REQUIRES esp-gsp
    PRIV_REQUIRES app_config esp-mosaico-bsp esp_event esp_netif esp_timer esp_wifi mbedtls nvs_flash)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB} "ui/main.json")
