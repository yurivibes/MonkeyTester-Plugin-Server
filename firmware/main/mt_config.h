/*
 * mt_config.h — the server's run-time network settings (MT control proto 3,
 * docs/mt-control.md "Run-time config"): key names, value checks, the
 * `config set` argument split and the `config get` JSON. Pure C, no ESP-IDF:
 * host unit-tested (test/host/test_mt_config.c). The NVS side lives in
 * netcfg.c.
 */
#ifndef MT_CONFIG_H_
#define MT_CONFIG_H_

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MT_CFG_WIFI_SSID = 0,
    MT_CFG_WIFI_PASSWORD,
    MT_CFG_IP,
    MT_CFG_NETMASK,
    MT_CFG_GATEWAY,
    MT_CFG_DNS,
    MT_CFG_COUNT
} mt_cfg_key_t;

#define MT_CFG_SSID_MAX      32  /* bytes */
#define MT_CFG_PASSWORD_MIN   8  /* bytes, when not empty */
#define MT_CFG_PASSWORD_MAX  64  /* bytes */
/* Longest value of any key, without the NUL. */
#define MT_CFG_VALUE_MAX     MT_CFG_PASSWORD_MAX
/* The `ip` value that means "use DHCP". */
#define MT_CFG_DHCP          "dhcp"

/* Key name ("wifi_ssid", ..., "dns"); also the NVS key in namespace mtcfg. */
const char *mt_cfg_key_name(mt_cfg_key_t key);

/* Key for a name, or -1 when unknown. */
int mt_cfg_key_find(const char *name);

/* Strict dotted quad: four decimal parts 0-255, no signs, no leading zeros
 * ("0" itself is fine), nothing else. out (may be NULL) gets the bytes. */
bool mt_cfg_parse_ip4(const char *s, unsigned char out[4]);

/* Check a value for a key. false: *err is the reply text ("bad ip",
 * "bad netmask", "bad gateway", "bad dns", "ssid too long",
 * "password too short", "password too long"). Rules:
 *   wifi_ssid      0-32 bytes (empty = the server does not join a network)
 *   wifi_password  empty (open network) or 8-64 bytes
 *   ip             dotted quad or "dhcp"
 *   netmask        dotted quad with contiguous one bits, not 0.0.0.0
 *   gateway        dotted quad
 *   dns            dotted quad or empty (= the gateway) */
bool mt_cfg_validate(mt_cfg_key_t key, const char *value, const char **err);

/* Split the arguments of `config set` in place: the key is the first word,
 * the value is everything after the ONE space or tab that follows it
 * (verbatim, so it may contain and start with spaces; "" when nothing
 * follows). false: *err = "missing key". */
bool mt_cfg_split_set(char *args, char **key, char **value);

/* One value per key. NULL counts as "". */
typedef struct {
    const char *v[MT_CFG_COUNT];
} mt_cfg_values_t;

/* `["ip","dns"]`: the keys whose bit (1u << key) is set in mask, in key
 * order. Returns the length, 0 if it does not fit. */
size_t mt_cfg_keys_json(unsigned mask, char *out, size_t cap);

/* The `config get` payload:
 *   {"config":{eff},"build":{build},"board":[keys],"password_set":b,
 *    "pending_reboot":b}
 * where {eff}/{build} hold wifi_ssid, ip, netmask, gateway, dns (never the
 * password); password_set = the effective password is not empty. Returns
 * the length, 0 if it does not fit. */
size_t mt_cfg_get_json(const mt_cfg_values_t *eff, const mt_cfg_values_t *build,
                       unsigned board_mask, bool pending_reboot,
                       char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MT_CONFIG_H_ */
