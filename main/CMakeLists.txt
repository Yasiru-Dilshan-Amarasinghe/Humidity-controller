idf_component_register(
    SRCS
        "main.c"
        "remote_api.c"
        "relay_control.c"
        "dht22_sensor.c"
        "rs485_sensor.c"
        "rotary_encoder.c"
        "oled_display.c"
        "web_ui.c"

    INCLUDE_DIRS
        "."

    PRIV_REQUIRES
        esp_driver_gpio
        esp_driver_uart
        esp_driver_i2c
        esp_timer
        esp_wifi
        esp_event
        esp_netif
        lwip
        esp_http_server
        esp_http_client
        mbedtls
        nvs_flash
        cjson

    EMBED_TXTFILES
        "web_ui.html"
)
