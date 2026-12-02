idf_component_register(
    SRCS "softap_web.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "web/index.html"
    REQUIRES esp_http_server esp_wifi esp_netif esp_timer json mbedtls log freertos esp_system esp_app_format
             wifi_manager config_manager sensor_streamer ota_update
)
