idf_component_register(SRCS "ap_recovery_update.c" "ap_recovery_stage.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../contracts/generated/c"
    REQUIRES esp_partition PRIV_REQUIRES mbedtls bootloader_support app_update esp_driver_usb_serial_jtag freertos spi_flash)
if(AP_EXPERIMENT_SPLIT_LAYOUT)
    target_sources(${COMPONENT_LIB} PRIVATE "ap_recovery_update_esp.c")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_EXPERIMENT_SPLIT_LAYOUT=1)
    if(DEFINED AP_EXPERIMENT_RECOVERY_ROOT)
        string(LENGTH "${AP_EXPERIMENT_RECOVERY_ROOT}" ap_root_length)
        if(NOT ap_root_length EQUAL 130 OR NOT AP_EXPERIMENT_RECOVERY_ROOT MATCHES "^04[0-9a-fA-F]+$")
            message(FATAL_ERROR "Experimental Recovery root must be an uncompressed P-256 public point in hex")
        endif()
        string(TOLOWER "${AP_EXPERIMENT_RECOVERY_ROOT}" ap_root_hex)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_RU_EXPERIMENT_ROOT="${ap_root_hex}")
    endif()
endif()
