idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES wifi_manager mqtt_publisher pulse_counter ota_server
                  nvs_flash esp_timer app_update
)
