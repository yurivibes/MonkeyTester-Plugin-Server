/*
 * server.h — the server's state on the device: the registry (server_core.c) behind
 * a mutex, its NVS persistence, identity, and the SNTP clock.
 * docs/server-protocol.md sections 2-4.
 */
#ifndef SERVER_H_
#define SERVER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "server_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the lock and load the registry from NVS. Call once from
 * app_main after nvs_flash_init. */
void server_init(void);

/* Identity from the STA MAC: device "tsserver-<last 6 hex>", "aa:bb:...". */
void        server_set_identity(const uint8_t mac[6]);
const char *server_device_name(void);
const char *server_mac_str(void);
const char *server_fw_version(void);

/* SNTP (CONFIG_SERVER_SNTP_SERVER); also sets the time zone for local
 * time (CONFIG_SERVER_TZ, used by mt/system/time). */
void      server_time_start(void);
bool      server_time_synced(void);
server_now_t server_now(void);

int server_sensor_count(void);

/* Is mac (normalised) in the registry? */
bool server_sensor_known(const char *mac);

/* Up to max registry macs (and, if online is not NULL, whether each is
 * online now) in slot order; returns how many. */
int server_sensor_list(char (*macs)[SERVER_MAC_STR_LEN + 1], bool *online, int max);

/* POST /report with this body (NUL-terminated). temp_override (MT
 * `sequence`): store this reading instead of the body's. Writes the JSON
 * answer into resp and returns the HTTP status (200, 400, 507). */
int server_post_report(const char *body, const float *temp_override,
                    char *resp, size_t cap);

/* GET /devices: malloc'd JSON (free it), or NULL when out of memory. */
char *server_devices_json(const float *temp_override, size_t *len);

/* GET /devices/<mac>[/history]: *out is malloc'd JSON (free it); returns
 * the HTTP status (200, 404 unknown device, 500 out of memory). */
int server_device_json(const char *mac, bool history, const float *temp_override,
                    char **out, size_t *len);

/* GET /info.json */
size_t server_info_json(char *buf, size_t cap);

/* DELETE /devices/<mac> and MT `forget`: false if unknown. */
bool server_forget(const char *mac);

/* MT `factory-reset`: erase the registry (NVS) and history. */
esp_err_t server_factory_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* SERVER_H_ */
