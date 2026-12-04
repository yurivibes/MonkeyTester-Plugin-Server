/*
 * wifi.c — the server's station (adapted from the Esp32-Sensor
 * firmware's wifi.c, without provisioning). The network is fixed at build
 * time (CONFIG_WIFI_SSID / CONFIG_WIFI_PASSWORD) and kept in RAM only, so
 * nothing stale in NVS can override it. A 1 Hz watchdog keeps the station
 * associated and restarts DHCP when an association gets no lease. Power
 * save is off: the server is a server.
 *
 * Addressing: a fixed IPv4 address (CONFIG_WIFI_STATIC_IP, default
 * 192.168.125.20, with netmask/gateway/DNS) unless that option is empty,
 * in which case the station uses DHCP.
 */

#include "wifi.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#include "mt_control.h"

static const char *TAG = "wifi";

/* How long to wait for DHCP after associating before tearing the
 * association down and starting over (restarts the DHCP client). */
#define WAIT_FOR_IP_SECONDS 15

static volatile bool    s_sta_connected = false; /* L2: associated */
static volatile bool    s_sta_ip        = false; /* L3: DHCP lease */
static volatile int64_t s_waiting_ip_us = 0;     /* associated since */
static char             s_sta_ip_str[16] = "";
static SemaphoreHandle_t s_sta_ip_mux = NULL;

void wifi_init_state(void)
{
    s_sta_ip_mux = xSemaphoreCreateMutex();
}

void wifi_get_sta_ip(char *dst, int max)
{
    xSemaphoreTake(s_sta_ip_mux, portMAX_DELAY);
    snprintf(dst, (size_t)max, "%s", s_sta_ip_str);
    xSemaphoreGive(s_sta_ip_mux);
}

const char *wifi_ssid(void)
{
    return CONFIG_WIFI_SSID;
}

static void apply_static_dns(void);

static void set_ip(const char *ip)
{
    xSemaphoreTake(s_sta_ip_mux, portMAX_DELAY);
    snprintf(s_sta_ip_str, sizeof(s_sta_ip_str), "%s", ip);
    xSemaphoreGive(s_sta_ip_mux);
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id,
                          void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!mt_wifi_off() && CONFIG_WIFI_SSID[0] != '\0') {
            ESP_LOGI(TAG, "STA started, connecting to \"%s\"...", CONFIG_WIFI_SSID);
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        s_sta_connected = true;
        s_waiting_ip_us = esp_timer_get_time();
        ESP_LOGI(TAG, "STA associated, waiting for IP...");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *evt = data;
        s_sta_connected = false;
        s_sta_ip = false;
        s_waiting_ip_us = 0;
        set_ip("");
        ESP_LOGW(TAG, "STA disconnected (reason %d), retrying", evt->reason);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&evt->ip_info.ip));
        set_ip(ip);
        apply_static_dns();
        s_sta_ip = true;
        s_waiting_ip_us = 0;
        ESP_LOGI(TAG, "STA connected, IP: %s  gw: " IPSTR, ip,
                 IP2STR(&evt->ip_info.gw));
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        s_sta_ip = false;
        set_ip("");
    }
}

static void wifi_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (mt_wifi_off() || CONFIG_WIFI_SSID[0] == '\0') {
            /* MT `wifi off`: stay down (mt_control disconnected). */
        } else if (!s_sta_connected) {
            esp_wifi_connect();
        } else if (!s_sta_ip && s_waiting_ip_us != 0 &&
                   esp_timer_get_time() - s_waiting_ip_us >=
                       (int64_t)WAIT_FOR_IP_SECONDS * 1000000) {
            ESP_LOGW(TAG, "no IP %d s after associating, reconnecting",
                     WAIT_FOR_IP_SECONDS);
            s_waiting_ip_us = 0;
            esp_wifi_disconnect();
            esp_wifi_connect();
        }
    }
}

/* Static addressing (CONFIG_WIFI_STATIC_IP non-empty), parsed once. */
static bool                 s_static      = false;
static esp_netif_dns_info_t s_static_dns  = { 0 };
static esp_netif_t         *s_sta_netif   = NULL;

static bool parse_ip4(const char *what, const char *str, esp_ip4_addr_t *dst)
{
    if (esp_netif_str_to_ip4(str, dst) != ESP_OK) {
        ESP_LOGE(TAG, "static %s \"%s\" is not an IPv4 address", what, str);
        return false;
    }
    return true;
}

/* Point the resolver at the static DNS server. esp_netif_set_ip_info()
 * clears the DNS servers, so this runs after it, and again on every
 * GOT_IP to survive reconnects. */
static void apply_static_dns(void)
{
    if (s_static) {
        esp_netif_set_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &s_static_dns);
    }
}

/* Stop the DHCP client and give the STA netif the fixed address. Runs
 * before esp_wifi_start(): the netif is down then, so no event fires;
 * esp-netif brings the address up and posts IP_EVENT_STA_GOT_IP itself on
 * each association (esp_netif_action_connected, DHCP stopped). Any parse
 * error leaves DHCP on. */
static void configure_static_ip(esp_netif_t *sta)
{
    const char *dns = CONFIG_WIFI_STATIC_DNS[0] != '\0'
                          ? CONFIG_WIFI_STATIC_DNS
                          : CONFIG_WIFI_STATIC_GATEWAY;
    esp_netif_ip_info_t ip = { 0 };
    esp_ip4_addr_t dns_ip;

    if (CONFIG_WIFI_STATIC_IP[0] == '\0') {
        ESP_LOGI(TAG, "addressing: DHCP");
        return;
    }
    if (!parse_ip4("ip", CONFIG_WIFI_STATIC_IP, &ip.ip) ||
        !parse_ip4("netmask", CONFIG_WIFI_STATIC_NETMASK, &ip.netmask) ||
        !parse_ip4("gateway", CONFIG_WIFI_STATIC_GATEWAY, &ip.gw) ||
        !parse_ip4("dns", dns, &dns_ip)) {
        ESP_LOGE(TAG, "addressing: falling back to DHCP");
        return;
    }

    esp_err_t err = esp_netif_dhcpc_stop(sta);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "dhcpc_stop: %s; addressing: DHCP", esp_err_to_name(err));
        return;
    }
    err = esp_netif_set_ip_info(sta, &ip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_ip_info: %s; addressing: DHCP", esp_err_to_name(err));
        esp_netif_dhcpc_start(sta);
        return;
    }

    s_static_dns.ip.type = ESP_IPADDR_TYPE_V4;
    s_static_dns.ip.u_addr.ip4 = dns_ip;
    s_sta_netif = sta;
    s_static = true;
    apply_static_dns();
    ESP_LOGI(TAG, "addressing: static " IPSTR "/" IPSTR " gw " IPSTR
                  " dns " IPSTR,
             IP2STR(&ip.ip), IP2STR(&ip.netmask), IP2STR(&ip.gw),
             IP2STR(&dns_ip));
}

void wifi_start(const char *hostname)
{
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta, hostname);
    configure_static_ip(sta);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL);
    esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL);

    wifi_config_t cfg = { 0 };
    strncpy((char *)cfg.sta.ssid, CONFIG_WIFI_SSID, sizeof(cfg.sta.ssid));
    strncpy((char *)cfg.sta.password, CONFIG_WIFI_PASSWORD,
            sizeof(cfg.sta.password));
    if (CONFIG_WIFI_PASSWORD[0] != '\0') {
        /* Minimum, not a preference: WPA2/WPA3 are still used when the AP
         * offers them. With the threshold left at OPEN the driver treats a
         * password as "WPA2 or better", so WPA-PSK-only routers fail with
         * reason 211 (NO_AP_FOUND_IN_AUTHMODE_THRESHOLD). */
        cfg.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
    }
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);

    if (CONFIG_WIFI_SSID[0] == '\0') {
        ESP_LOGE(TAG, "no Wi-Fi network configured (CONFIG_WIFI_SSID is "
                      "empty); rebuild with SERVER_WIFI_SSID set");
    }
    xTaskCreate(&wifi_task, "wifi_task", 3072, NULL, 5, NULL);
}
