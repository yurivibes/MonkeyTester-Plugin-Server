/*
 * netcfg.h — the server's network settings on the device (docs/mt-control.md
 * "Network settings"): the build-time (Kconfig) values, filled by the flake
 * from the SERVER_* variables. Nothing changes them at run time: a new value
 * means building and flashing a new firmware. Key names and value checks:
 * mt_config.h.
 *
 * Firmware from before MT control proto 4 could save overrides in the NVS
 * namespace "mtcfg"; this firmware never reads it, so a board flashed with
 * it runs on its build-time values even if such a namespace is left over.
 */
#ifndef NETCFG_H_
#define NETCFG_H_

#include "mt_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Check and log the build-time values. Call once from app_main before
 * wifi_start. */
void netcfg_init(void);

/* The build-time value ("" never NULL; `ip` is "dhcp" when
 * CONFIG_WIFI_STATIC_IP is empty). */
const char *netcfg_value(mt_cfg_key_t key);

#ifdef __cplusplus
}
#endif

#endif /* NETCFG_H_ */
