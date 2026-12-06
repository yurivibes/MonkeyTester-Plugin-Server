set(srcs "main.c" "server.c" "server_core.c" "server_mdns.c" "http_server.c"
         "wifi.c" "netcfg.c" "mt_control.c" "mt_rules.c" "mt_config.c")
# The MQTT broker + live feed exist in test builds only (CONFIG_MT_CONTROL,
# the flake's `…-test` packages): mqtt_broker.h / mqtt_feed.h turn every
# call into a no-op otherwise, so the release firmware is unchanged.
if(CONFIG_MT_CONTROL)
    list(APPEND srcs "mqtt_codec.c" "mqtt_broker.c" "mqtt_feed.c")
endif()

idf_component_register(
    SRCS ${srcs}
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