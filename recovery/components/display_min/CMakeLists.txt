idf_component_register(
  SRCS "../../../firmware/components/bsp/src/bsp_display.c"
  INCLUDE_DIRS "../../../firmware/components/bsp/include"
  REQUIRES esp_lcd esp_driver_spi esp_driver_ledc esp_driver_gpio
)
