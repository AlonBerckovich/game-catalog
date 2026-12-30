idf_component_register(
    SRCS "main.c" "ui.c" "net.c" "catalog.c" "store.c" "stock.c" "site.c" "portal.c" "debug.c"
         "fonts/gd_font_14.c" "fonts/gd_font_16.c" "fonts/gd_font_20.c"
         "fonts/gd_font_24.c" "fonts/gd_font_32.c" "fonts/gd_font_48.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp32_p4_s070_wba
        nvs_flash
        esp_timer
        spiffs
        esp_wifi
        esp_netif
        esp_event
        esp_http_client
        esp_http_server
        mbedtls
        json
        lwip
)
