idf_component_register(SRCS "ap_honor_core.c" "ap_honor_esp.c" "ap_honor_signature.c" "ap_honor_root.c"
  INCLUDE_DIRS "include" PRIV_REQUIRES nvs_flash esp_partition mbedtls esp_hw_support)
