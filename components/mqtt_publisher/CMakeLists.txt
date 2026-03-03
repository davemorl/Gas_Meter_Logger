idf_component_register(
    SRCS "src/mqtt_publisher.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES mqtt nvs_flash esp_timer json wifi_manager pulse_counter
)
