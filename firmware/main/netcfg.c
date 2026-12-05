/*
 * netcfg.c — the server's network settings on the device (see netcfg.h).
 */

#include "netcfg.h"

#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "netcfg";

static const char *const s_build[MT_CFG_COUNT] = {
    [MT_CFG_WIFI_SSID]     = CONFIG_WIFI_SSID,
    [MT_CFG_WIFI_PASSWORD] = CONFIG_WIFI_PASSWORD,
    [MT_CFG_IP]            = CONFIG_WIFI_STATIC_IP, /* "" = DHCP, see netcfg_value */
    [MT_CFG_NETMASK]       = CONFIG_WIFI_STATIC_NETMASK,
    [MT_CFG_GATEWAY]       = CONFIG_WIFI_STATIC_GATEWAY,
    [MT_CFG_DNS]           = CONFIG_WIFI_STATIC_DNS,
};

const char *netcfg_value(mt_cfg_key_t key)
{
    if ((unsigned)key >= MT_CFG_COUNT) {
        return "";
    }
    if (key == MT_CFG_IP && s_build[key][0] == '\0') {
        return MT_CFG_DHCP;
    }
    return s_build[key];
}

void netcfg_init(void)
{
    /* The plugin checks every value before it builds, so this only fires
     * for a hand-made build; wifi.c falls back to DHCP on a bad address. */
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        const char *err = NULL;
        if (!mt_cfg_validate((mt_cfg_key_t)k, netcfg_value((mt_cfg_key_t)k), &err)) {
            ESP_LOGW(TAG, "build-time %s: %s", mt_cfg_key_name((mt_cfg_key_t)k), err);
        }
    }
    ESP_LOGI(TAG, "network settings: the build-time values (ssid \"%s\", ip %s)",
             netcfg_value(MT_CFG_WIFI_SSID), netcfg_value(MT_CFG_IP));
}
