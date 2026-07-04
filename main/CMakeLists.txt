idf_component_register(SRCS "main.c" "wifi_ap.c" "web_server.c" "tower_state.c" "audio_relay.c" "boot_logo.c" "boot_logo_assets.c"
                        INCLUDE_DIRS "."
                        REQUIRES driver esp_lcd esp_lcd_ili9341 es8311 esp_driver_i2s esp_timer esp_driver_uart esp_wifi esp_http_server esp_https_server esp_netif nvs_flash esp_event espressif__mdns
                        EMBED_TXTFILES "web_client.html" "admin.html" "server_cert.pem" "server_key.pem")
