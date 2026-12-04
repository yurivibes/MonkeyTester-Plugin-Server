/*
 * wifi.h — the server's station: joins the build-time network
 * (CONFIG_WIFI_SSID / CONFIG_WIFI_PASSWORD; the server has no provisioning in
 * v1) and keeps it joined.
 */
#ifndef WIFI_H_
#define WIFI_H_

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

/* The configured SSID (CONFIG_WIFI_SSID). */
const char *wifi_ssid(void);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_H_ */
