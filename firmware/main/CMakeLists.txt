idf_component_register(
    SRCS "main.c"
    REQUIRES esp_driver_gpio esp_driver_i2c esp_timer esp_wifi esp_event esp_netif nvs_flash
)
