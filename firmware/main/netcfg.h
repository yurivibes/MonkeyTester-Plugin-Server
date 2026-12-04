/*
 * netcfg.h — the server's network settings on the device (docs/mt-control.md
 * "Run-time config"): the build-time (Kconfig) values, the values saved on
 * the board (NVS namespace "mtcfg", test builds only) and the values the
 * station uses since boot. Key names and value checks: mt_config.h.
 *
 * Effective value = the board's saved value if one is set, else the
 * build-time one. Release builds (no CONFIG_MT_CONTROL) use the build-time
 * values only and never read mtcfg.
 */
#ifndef NETCFG_H_
#define NETCFG_H_

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "sdkconfig.h"

#include "mt_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Read the values the station uses until the next reboot. Call once from
 * app_main after nvs_flash_init and before wifi_start. */
void netcfg_init(void);

/* The value in use since boot ("" never NULL; `ip` is "dhcp" for DHCP). */
const char *netcfg_boot(mt_cfg_key_t key);

/* The build-time (Kconfig) value (`ip` "dhcp" when CONFIG_WIFI_STATIC_IP
 * is empty). */
const char *netcfg_build(mt_cfg_key_t key);

#if CONFIG_MT_CONTROL

/* Bit (1u << key) for every key saved on the board. */
unsigned netcfg_saved_mask(void);

/* The effective value now (saved, else build-time) into buf. It differs
 * from netcfg_boot() after a `config set`/`config reset` until the reboot. */
void netcfg_effective(mt_cfg_key_t key, char *buf, size_t cap);

/* Save a (checked) value / drop one saved key (key < 0: all of them). */
esp_err_t netcfg_save(mt_cfg_key_t key, const char *value);
esp_err_t netcfg_reset(int key);

/* Any effective value differs from the one in use since boot. */
bool netcfg_pending_reboot(void);

#endif /* CONFIG_MT_CONTROL */

#ifdef __cplusplus
}
#endif

#endif /* NETCFG_H_ */
