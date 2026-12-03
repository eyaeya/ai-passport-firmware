idf_component_register(SRCS "ap_sync.c" "ap_sync_tcp.c" "ap_sync_json.c" "ap_sync_time_cache.c" "ap_firmware_identity.c"
    "ap_sync_bootstrap.c" "ap_sync_preflight.c" "ap_sync_tcp_pool.c"
    INCLUDE_DIRS "include" "../../../contracts/generated/c"
    REQUIRES ap_store ap_auth lwip bt esp_wifi esp_netif esp_event esp_timer json
    PRIV_REQUIRES esp_hw_support esp_security esp_app_format ap_recovery_update)
if(AP_EXPERIMENT_SPLIT_LAYOUT)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_EXPERIMENT_SPLIT_LAYOUT=1)
endif()
idf_build_get_property(ap_sync_project PROJECT_NAME)
if(ap_sync_project STREQUAL "ai_passport_val")
  target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_VALIDATION_BUILD=1)
endif()
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=memp_malloc" "-Wl,--wrap=memp_free"
    "-Wl,--wrap=memp_malloc_pool" "-Wl,--wrap=memp_free_pool"
    "-Wl,--undefined=__wrap_memp_malloc_pool"
    "-Wl,--undefined=__wrap_memp_free_pool")
