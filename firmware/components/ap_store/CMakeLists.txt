idf_component_register(SRCS "ap_store_core.c" "ap_store_esp.c" "sha256.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../contracts/generated/c"
    PRIV_REQUIRES esp_partition freertos)
