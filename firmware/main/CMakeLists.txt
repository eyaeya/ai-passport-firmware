idf_component_register(SRCS "main.c" "product_app.c" INCLUDE_DIRS "."
    REQUIRES bsp opus nvs_flash esp_partition esp_timer esp_pm esp_hw_support
             esp_wifi bt esp_netif lwip ap_clock ap_metrics ap_audio ap_store
             ap_owner ap_handoff ap_sync ap_auth ap_identity ap_ui ap_honor ap_recovery_update)
if(AP_EXPERIMENT_SPLIT_LAYOUT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_EXPERIMENT_SPLIT_LAYOUT=1)
endif()
