idf_component_register(
    SRCS "main.c" "server.c" "server_core.c" "server_mdns.c" "http_server.c"
         "wifi.c" "netcfg.c" "mt_control.c" "mt_rules.c" "mt_config.c"
         "mqtt_codec.c" "mqtt_broker.c" "mqtt_feed.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_http_server
        http_parser
        esp_driver_uart
        esp_wifi
        esp_netif
        esp_event
        esp_timer
        esp_app_format
        nvs_flash
        esp_hw_support
        lwip
        # espressif/mdns from esp-protocols, vendored by the flake
        # (MDNS_COMPONENT_DIR, see the top-level CMakeLists.txt)
        mdns
)