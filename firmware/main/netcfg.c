/*
 * netcfg.c — the server's network settings on the device (see netcfg.h).
 */

#include "netcfg.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

#define NETCFG_NVS_NS "mtcfg"

static const char *const s_build[MT_CFG_COUNT] = {
    [MT_CFG_WIFI_SSID]     = CONFIG_WIFI_SSID,
    [MT_CFG_WIFI_PASSWORD] = CONFIG_WIFI_PASSWORD,
    [MT_CFG_IP]            = CONFIG_WIFI_STATIC_IP, /* "" = DHCP, see netcfg_build */
    [MT_CFG_NETMASK]       = CONFIG_WIFI_STATIC_NETMASK,
    [MT_CFG_GATEWAY]       = CONFIG_WIFI_STATIC_GATEWAY,
    [MT_CFG_DNS]           = CONFIG_WIFI_STATIC_DNS,
};

static char s_boot[MT_CFG_COUNT][MT_CFG_VALUE_MAX + 1];

const char *netcfg_build(mt_cfg_key_t key)
{
    if ((unsigned)key >= MT_CFG_COUNT) {
        return "";
    }
    if (key == MT_CFG_IP && s_build[key][0] == '\0') {
        return MT_CFG_DHCP;
    }
    return s_build[key];
}

const char *netcfg_boot(mt_cfg_key_t key)
{
    return (unsigned)key < MT_CFG_COUNT ? s_boot[key] : "";
}

#if CONFIG_MT_CONTROL

static const char *TAG = "netcfg";

/* The saved value of key into buf; false when none (or unreadable/invalid:
 * a saved value that fails the checks is ignored, the build value wins). */
static bool saved_get(nvs_handle_t h, mt_cfg_key_t key, char *buf, size_t cap)
{
    size_t len = cap;
    if (nvs_get_str(h, mt_cfg_key_name(key), buf, &len) != ESP_OK) {
        return false;
    }
    if (!mt_cfg_validate(key, buf, NULL)) {
        ESP_LOGW(TAG, "ignoring invalid saved %s", mt_cfg_key_name(key));
        return false;
    }
    return true;
}

void netcfg_effective(mt_cfg_key_t key, char *buf, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open(NETCFG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        bool found = saved_get(h, key, buf, cap);
        nvs_close(h);
        if (found) {
            return;
        }
    }
    snprintf(buf, cap, "%s", netcfg_build(key));
}

unsigned netcfg_saved_mask(void)
{
    unsigned mask = 0;
    nvs_handle_t h;
    if (nvs_open(NETCFG_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    char buf[MT_CFG_VALUE_MAX + 1];
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        if (saved_get(h, (mt_cfg_key_t)k, buf, sizeof(buf))) {
            mask |= 1u << k;
        }
    }
    nvs_close(h);
    return mask;
}

esp_err_t netcfg_save(mt_cfg_key_t key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NETCFG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, mt_cfg_key_name(key), value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    ESP_LOGI(TAG, "saved %s (%s)", mt_cfg_key_name(key), esp_err_to_name(err));
    return err;
}

esp_err_t netcfg_reset(int key)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NETCFG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (key < 0) {
        err = nvs_erase_all(h);
    } else {
        err = nvs_erase_key(h, mt_cfg_key_name((mt_cfg_key_t)key));
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    ESP_LOGI(TAG, "reset %s (%s)", key < 0 ? "all" : mt_cfg_key_name((mt_cfg_key_t)key),
             esp_err_to_name(err));
    return err;
}

bool netcfg_pending_reboot(void)
{
    char buf[MT_CFG_VALUE_MAX + 1];
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        netcfg_effective((mt_cfg_key_t)k, buf, sizeof(buf));
        if (strcmp(buf, s_boot[k]) != 0) {
            return true;
        }
    }
    return false;
}

void netcfg_init(void)
{
    unsigned mask = 0;
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        netcfg_effective((mt_cfg_key_t)k, s_boot[k], sizeof(s_boot[k]));
        if (strcmp(s_boot[k], netcfg_build((mt_cfg_key_t)k)) != 0) {
            mask |= 1u << k;
        }
    }
    char keys[96];
    mt_cfg_keys_json(netcfg_saved_mask(), keys, sizeof(keys));
    ESP_LOGI(TAG, "network settings: saved on the board %s, %s", keys,
             mask ? "overriding the build values" : "same as the build values");
}

#else /* !CONFIG_MT_CONTROL: build-time values only */

void netcfg_init(void)
{
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        snprintf(s_boot[k], sizeof(s_boot[k]), "%s", netcfg_build((mt_cfg_key_t)k));
    }
}

#endif /* CONFIG_MT_CONTROL */