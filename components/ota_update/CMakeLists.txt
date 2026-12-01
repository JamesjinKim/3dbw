idf_component_register(
    SRCS "ota_update.c"
    INCLUDE_DIRS "."
    REQUIRES app_update esp_http_client esp_app_format esp_timer mbedtls json log freertos esp_system
)
