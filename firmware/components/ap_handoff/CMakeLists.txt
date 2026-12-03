idf_component_register(SRCS "ap_handoff.c" "ap_handoff_esp.c" INCLUDE_DIRS "include" REQUIRES spi_flash mbedtls ap_recovery_update
    PRIV_REQUIRES bootloader_support esp_app_format)
if(AP_EXPERIMENT_SPLIT_LAYOUT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_EXPERIMENT_SPLIT_LAYOUT=1)
endif()
