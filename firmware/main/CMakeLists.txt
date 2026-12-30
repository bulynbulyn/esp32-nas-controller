idf_component_register(
    SRCS "main.c" "wifi_mgr.c" "time_sync.c" "nas_ctl.c" "event_log.c" "web_server.c" "mqtt_bridge.c" "bemfa_bridge.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif nvs_flash lwip
    PRIV_REQUIRES esp_timer esp_driver_gpio libssh2_esp esp_http_server json app_update esp_partition esp_app_format mqtt mbedtls esp_hw_support
    EMBED_TXTFILES "esp32_nas_rsa" "esp32_nas_rsa.pub" "web_page.html"
)
