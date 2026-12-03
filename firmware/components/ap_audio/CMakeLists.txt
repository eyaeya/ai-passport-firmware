idf_component_register(SRCS "ap_audio.c" "ap_tone.c" "ap_gain.c" INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "../../../contracts/generated/c"
    REQUIRES ap_metrics bsp ap_store opus esp_timer)
