/*
 * Esp32-Server — ESP32 / ESP32-C3 firmware
 *
 * The server collects every Esp32-Sensor board's readings and is the
 * only thing the app talks to (docs/server-protocol.md, proto 1):
 *
 *   sensor ──POST /report──▶ server ◀──GET /devices, /devices/<mac>/history── app
 *
 *   - Discovery: mDNS/DNS-SD _tsserver._tcp, instance + hostname
 *     tsserver-<last 6 hex of the STA MAC>, TXT proto/mac/fw   (server_mdns.c)
 *   - Registry: up to 16 sensors keyed by MAC, kept in NVS; per-minute
 *     history of the last 3 h in RAM; online rule; SNTP time (server.c,
 *     server_core.c)
 *   - HTTP API: POST /report, GET /info.json, GET /devices,
 *     GET /devices/<mac>[/history], DELETE /devices/<mac> (http_server.c)
 *   - Wi-Fi: station on the build-time network, or in test builds the
 *     settings saved on the board with MT `config set` (wifi.c, netcfg.c)
 *   - Test builds (MT_CONTROL): `@mt` serial test control, role "server"
 *     (mt_control.c, mt_rules.c, docs/mt-control.md)
 *
 * Layout:
 *   server_core.c     pure logic: registry, history, JSON (host unit-tested)
 *   server.c          registry lock, NVS, identity, SNTP
 *   http_server.c  HTTP API + MT rule gate
 *   server_mdns.c     DNS-SD advertisement
 *   wifi.c         station + re-association watchdog
 *   netcfg.c       network settings: build-time values + NVS overrides
 *   mt_config.c    config key checks + `config get` JSON (host unit-tested)
 *   mt_control.c   serial test control (MT_CONTROL builds only)
 *   mt_rules.c     MT rule language (host unit-tested)
 */

#include <stdint.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "nvs_flash.h"

#include "http_server.h"
#include "server.h"
#include "server_mdns.h"
#include "mt_control.h"
#include "netcfg.h"
#include "wifi.h"

static const char *TAG = "tsserver";

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    server_set_identity(mac);
    ESP_LOGI(TAG, "Esp32-Server %s: %s (%s), proto 1",
             server_fw_version(), server_device_name(), server_mac_str());

    wifi_init_state();
    netcfg_init();
    server_init();
    http_server_start();
    wifi_start(server_device_name());
    server_time_start();
    server_mdns_start(CONFIG_HTTP_PORT);
    mt_control_start();
}