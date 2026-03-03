idf_component_register(
    SRCS "src/pulse_counter.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES driver nvs_flash esp_timer
)
