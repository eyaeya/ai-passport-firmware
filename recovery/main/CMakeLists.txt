idf_component_register(
    SRCS "recovery_main.c" "ui_min.c" "wifi_install.c" "recovery_clock.c" "upload_protocol.c" "upload_gatt.c" "upload_socket.c" "local_upload.c"
    INCLUDE_DIRS "."
    REQUIRES display_min bt mbedtls nvs_flash spi_flash esp_wifi esp_netif esp_http_client bootloader_support esp_timer ap_recovery_update
)
if(AP_EXPERIMENT_SPLIT_LAYOUT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_EXPERIMENT_SPLIT_LAYOUT=1)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u ap_staged_upload_descriptor")
endif()
