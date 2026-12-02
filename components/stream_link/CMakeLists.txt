idf_component_register(
    SRCS "stream_link.c"
    INCLUDE_DIRS "."
    REQUIRES sensor_streamer wifi_manager ota_update softap_web lwip esp_timer esp_app_format esp_hw_support esp_wifi
)
