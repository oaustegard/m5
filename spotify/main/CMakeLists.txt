idf_component_register(
    SRCS "main.cpp" "spotify.c" "provision.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash esp_wifi esp_netif esp_event esp_http_server esp_http_client esp_timer mbedtls lwip esp_driver_uart json)
