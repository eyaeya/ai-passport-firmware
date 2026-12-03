idf_component_register(SRCS "ap_ui.c" "ap_confetti.c"
  "fonts/ap_font_14.c" "fonts/ap_font_15.c" "fonts/ap_font_16.c" "fonts/ap_font_18.c"
  "fonts/ap_font_20.c" "fonts/ap_font_22.c" "fonts/ap_font_26.c" "fonts/ap_font_48.c"
  INCLUDE_DIRS "include" REQUIRES bsp ap_owner esp_timer)
idf_build_get_property(ap_ui_project PROJECT_NAME)
if(ap_ui_project STREQUAL "ai_passport_val")
  target_compile_definitions(${COMPONENT_LIB} PRIVATE AP_VALIDATION_BUILD=1)
endif()
