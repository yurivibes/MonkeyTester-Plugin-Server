/*
 * wifi.h — the server's station: joins the network read at boot (netcfg.h:
 * the build-time values, or in test builds the ones saved with MT
 * `config set`; the server has no provisioning) and keeps it joined.
 */
#ifndef WIFI_H_
#define WIFI_H_

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create the STA-IP lock. Call once from app_main before anything reads
 * the IP. */
void wifi_init_state(void);

/* Create the default STA netif (hostname = name), configure the station
 * with the build-time credentials, register the events, start Wi-Fi and
 * the 1 Hz re-association watchdog. */
void wifi_start(const char *hostname);

/* Current STA address ("192.168.1.50") or "" (no lease). Thread-safe. */
void wifi_get_sta_ip(char *dst, int max);

/* The SSID in use since boot (netcfg_boot(MT_CFG_WIFI_SSID)). */
const char *wifi_ssid(void);

/* true: the station runs on its static address; false: DHCP (`ip` is
 * "dhcp", or the static settings did not parse). Valid after wifi_start. */
bool wifi_static_ip(void);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_H_ */