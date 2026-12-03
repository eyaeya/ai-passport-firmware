idf_component_register(
    SRCS "src/bsp_i2c.c"
         "src/bsp_display.c"
         "src/bsp_display_lvgl.c"
         "src/bsp_button.c"
         "src/bsp_audio.c"
         "src/bsp_audio_tx_drain.c"
         "src/bsp_es8311_sleep_check.c"
         "src/bsp_battery.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_driver_i2c esp_driver_i2s esp_lcd esp_lvgl_port button esp_adc esp_codec_dev
    PRIV_REQUIRES esp_timer esp_hw_support
)
idf_build_get_property(ap_bsp_project PROJECT_NAME)
if(ap_bsp_project STREQUAL "ai_passport_val")
    target_sources(${COMPONENT_LIB} PRIVATE "src/bsp_display_perf.c")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_VALIDATION_BUILD=1)
endif()
