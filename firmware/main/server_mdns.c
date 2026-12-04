/*
 * server_mdns.c — DNS-SD advertisement (docs/server-protocol.md section 1):
 * service _tsserver._tcp on the HTTP port, instance name and hostname
 * tsserver-<last 6 hex of the STA MAC>, TXT proto=1 mac=<mac> fw=<version>.
 *
 * mDNS is the espressif/mdns component (esp-protocols), vendored by the
 * flake (see CMakeLists.txt, MDNS_COMPONENT_DIR). It follows the default
 * STA netif by itself, so the service is announced whenever the station
 * gets an address.
 */

#include "server_mdns.h"

#include <stdio.h>

#include "esp_log.h"
#include "mdns.h"

#include "server.h"
#include "server_core.h"

static const char *TAG = "mdns";

#define SERVER_SERVICE_TYPE  "_tsserver"
#define SERVER_SERVICE_PROTO "_tcp"

void server_mdns_start(uint16_t port)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return;
    }
    const char *name = server_device_name();
    mdns_hostname_set(name);
    mdns_instance_name_set(name);

    static char proto[4];
    snprintf(proto, sizeof(proto), "%d", SERVER_PROTO);
    mdns_txt_item_t txt[] = {
        { "proto", proto },
        { "mac",   server_mac_str() },
        { "fw",    server_fw_version() },
    };
    err = mdns_service_add(name, SERVER_SERVICE_TYPE, SERVER_SERVICE_PROTO, port,
                           txt, sizeof(txt) / sizeof(txt[0]));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_service_add failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "advertising %s.%s.%s port %u (%s.local), proto=%s mac=%s fw=%s",
             name, SERVER_SERVICE_TYPE, SERVER_SERVICE_PROTO, port, name, proto,
             server_mac_str(), server_fw_version());
}
