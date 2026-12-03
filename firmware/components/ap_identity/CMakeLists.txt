idf_component_register(SRCS "ap_identity.c" "ap_identity_crypto.c" "ap_identity_esp.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../contracts/generated/c"
    PRIV_REQUIRES mbedtls nvs_flash esp_partition esp_hw_support)
