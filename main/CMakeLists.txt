idf_component_register(SRCS "main.c" "epd.c" "ble_xfer.c" "device_info.c" "todo_draw.c" "clock_draw.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES bt nvs_flash esp_partition esp_driver_gpio esp_adc spi_flash esp_timer esp_app_format)
