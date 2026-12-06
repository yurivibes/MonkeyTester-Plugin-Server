/*
 * server_core.h — the server's pure logic (docs/server-protocol.md sections 2-4):
 * POST /report parsing, the 16-sensor registry with its eviction rule, the
 * per-minute 3-hour history, the online rule, the NVS record format and
 * every JSON document the server serves.
 *
 * No ESP-IDF dependencies: all clocks come in as a server_now_t, all storage
 * and locking is the caller's (server.c). Unit-tested on the host
 * (test/host/test_server_core.c, test/host/run.sh).
 */
#ifndef SERVER_CORE_H_
#define SERVER_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SERVER_PROTO             1
#define SERVER_MAX_SENSORS       16
#define SERVER_HISTORY_POINTS    180     /* 3 h ...                  */
#define SERVER_HISTORY_STEP_S    60      /* ... one point per minute */
#define SERVER_PERSIST_EVERY_MS  60000   /* NVS write at most once per minute per sensor */
#define SERVER_ONLINE_MIN_S      15      /* online: age < max(3 * interval_s, 15 s) */
#define SERVER_ONLINE_FACTOR     3
#define SERVER_REPORT_BODY_MAX   1024    /* sensors send <= 512; be lenient */

#define SERVER_MAC_STR_LEN  17           /* "aa:bb:cc:dd:ee:ff" */
#define SERVER_DEVICE_MAX   32           /* incl. NUL */
#define SERVER_FW_MAX       32           /* incl. NUL */
#define SERVER_IP_MAX       40           /* incl. NUL (room for IPv6 text) */
#define SERVER_NVS_KEY_MAX  16           /* incl. NUL; NVS keys are <= 15 chars */

/* Clocks. up_ms: monotonic uptime (always valid). epoch_ms: Unix epoch
 * milliseconds from SNTP, 0 while the server's clock is not synced. */
typedef struct {
    int64_t up_ms;
    int64_t epoch_ms;
} server_now_t;

/* ─────────────────────────── POST /report ─────────────────────────── */

typedef struct {
    char  mac[SERVER_MAC_STR_LEN + 1]; /* normalised: lower case, colons */
    char  device[SERVER_DEVICE_MAX];
    char  ip[SERVER_IP_MAX];
    char  fw[SERVER_FW_MAX];
    int   interval_s;
    bool  has_temp;                 /* temperature_c is a number (not null) */
    float temperature_c;
    bool  ok;
    int   err;
} server_report_t;

/* Parse a POST /report body (NUL-terminated JSON object). Required:
 * "proto":1 and a valid "mac". Optional (defaults): device/ip/fw "",
 * interval_s 3, temperature_c null, ok = (temperature_c is a number),
 * err 0. Unknown fields are ignored. On failure *err is a static message
 * for the 400 body. */
bool server_report_parse(const char *json, server_report_t *out, const char **err);

/* "AA:bb:..." (exactly 17 chars from in, len given) -> lower-case
 * "aa:bb:cc:dd:ee:ff" in out (18 bytes). False if not a MAC. */
bool server_mac_normalize(const char *in, size_t len, char *out);

/* ─────────────────────────── registry ─────────────────────────── */

/* One history point. t = uptime second of the reading + 1 (0 = empty). */
typedef struct {
    uint32_t t;
    float    temp;
} server_point_t;

typedef struct {
    bool    used;
    char    mac[SERVER_MAC_STR_LEN + 1];
    char    device[SERVER_DEVICE_MAX];
    char    ip[SERVER_IP_MAX];
    char    fw[SERVER_FW_MAX];
    int     interval_s;
    bool    has_temp;
    float   temperature_c;
    bool    ok;
    int     err;
    /* Reported since boot? Sensors restored from NVS are not until they
     * report again (and are offline meanwhile). */
    bool    seen;
    int64_t seen_up_ms;      /* uptime of the last report (seen) */
    int64_t seen_epoch_ms;   /* epoch of the last report, 0 = unknown */
    int64_t persisted_up_ms; /* uptime of the last NVS write */
    server_point_t hist[SERVER_HISTORY_POINTS]; /* ring, slot = minute % 180 */
} server_sensor_t;

typedef struct {
    server_sensor_t s[SERVER_MAX_SENSORS];
} server_registry_t;

typedef enum {
    SERVER_REPORT_STORED = 0,
    SERVER_REPORT_FULL, /* 16 known, all online: 507, nothing stored */
} server_report_result_t;

typedef struct {
    int  slot;                       /* where the sensor is now */
    bool registered;                 /* first report: new entry */
    bool persist;                    /* caller should write it to NVS now */
    bool evicted;                    /* another sensor was dropped for it */
    char evicted_mac[SERVER_MAC_STR_LEN + 1];
} server_report_outcome_t;

void server_registry_clear(server_registry_t *reg);
int  server_registry_count(const server_registry_t *reg);
/* Slot of mac (normalised), or -1. */
int  server_registry_find(const server_registry_t *reg, const char *mac);
/* Apply a report: registers an unknown mac (evicting the sensor offline
 * for the longest time when full), updates the last reading and adds a
 * history point for a good reading. */
server_report_result_t server_registry_report(server_registry_t *reg,
                                        const server_report_t *rep,
                                        server_now_t now,
                                        server_report_outcome_t *out);
/* The caller wrote slot to NVS at now.up_ms. */
void server_registry_mark_persisted(server_registry_t *reg, int slot, int64_t up_ms);
/* Forget a sensor (registry + history). False if unknown. */
bool server_registry_forget(server_registry_t *reg, const char *mac);

/* Online rule: reported since boot and the last report is younger than
 * max(3 * interval_s, 15 s). */
bool    server_sensor_online(const server_sensor_t *s, server_now_t now);
/* Seconds-resolution age of the last report in ms (uptime based; for a
 * sensor restored from NVS: epoch based when both stamps are known, else
 * the server's uptime). */
int64_t server_sensor_age_ms(const server_sensor_t *s, server_now_t now);
/* last_seen_ms for the API: 0 while the server's clock is not synced. */
int64_t server_sensor_last_seen_ms(const server_sensor_t *s, server_now_t now);
/* Number of history points currently held (within the last 3 h). */
int     server_sensor_history_count(const server_sensor_t *s, server_now_t now);

/* ─────────────────────────── NVS record ─────────────────────────── */

#define SERVER_PERSIST_VERSION 1

/* Fixed-layout NVS blob, one per sensor (key: server_nvs_key). */
typedef struct {
    uint8_t version;
    uint8_t has_temp;
    uint8_t ok;
    uint8_t reserved;
    int32_t interval_s;
    int32_t err;
    float   temperature_c;
    int64_t last_seen_ms; /* epoch, 0 = unknown */
    char    mac[SERVER_MAC_STR_LEN + 1];
    char    device[SERVER_DEVICE_MAX];
    char    ip[SERVER_IP_MAX];
    char    fw[SERVER_FW_MAX];
} server_persist_t;

/* "s" + 12 hex digits of the mac, e.g. "s7cdfa1a48f44". */
void server_nvs_key(const char *mac, char *key /* SERVER_NVS_KEY_MAX */);
void server_sensor_to_persist(const server_sensor_t *s, server_now_t now,
                           server_persist_t *out);
/* Add a sensor read back from NVS (not seen since boot, no history).
 * False if the record is invalid, already present, or the registry is
 * full. */
bool server_registry_restore(server_registry_t *reg, const server_persist_t *p);

/* ─────────────────────────── JSON ─────────────────────────── */

/* Buffer sizes that always fit (strings are JSON-escaped, so device/ip/fw
 * may grow up to 6x in theory; the sizes cover the realistic worst case,
 * and the builders return 0 instead of truncating). */
#define SERVER_JSON_DEVICE_MAX   448
#define SERVER_JSON_DEVICES_MAX  (4 + SERVER_MAX_SENSORS * (SERVER_JSON_DEVICE_MAX + 1))
#define SERVER_JSON_HISTORY_MAX  (96 + SERVER_HISTORY_POINTS * 72)
#define SERVER_JSON_INFO_MAX     384

/* temp_override: NULL = the real values; else every temperature_c is
 * this value (and ok true, err 0) — the MT `sequence` rule.
 * All builders return the length written (NUL-terminated), or 0 if cap
 * was too small. */
size_t server_json_device(const server_sensor_t *s, server_now_t now,
                       const float *temp_override, char *buf, size_t cap);
/* Every known sensor, sorted by mac. */
size_t server_json_devices(const server_registry_t *reg, server_now_t now,
                        const float *temp_override, char *buf, size_t cap);
/* {"mac","interval_s":60,"readings":[{"ts_ms","age_s","temperature_c"}]},
 * oldest first. ts_ms is 0 while the clock is not synced. */
size_t server_json_history(const server_sensor_t *s, server_now_t now,
                        const float *temp_override, char *buf, size_t cap);

typedef struct {
    const char *device;
    const char *mac;
    const char *fw;
    const char *ip;
    bool        time_synced;
    int         sensors;
    int         mqtt_port;   /* broker port, 0 = broker not running,
                                -1 = no broker in this build (no field) */
} server_info_t;

size_t server_json_info(const server_info_t *info, char *buf, size_t cap);

/* The mt/system/time display string (server-protocol.md 4a): 12-hour, no
 * leading zero, no space — "9:07AM", "10:22PM", "12:05AM". hour 0-23,
 * minute 0-59. Returns the length (0 if cap is too small). */
size_t server_format_clock12(int hour, int minute, char *buf, size_t cap);

/* The mt/system/time payload: {"time":"10:22PM"}. */
#define SERVER_JSON_TIME_MAX 32
size_t server_json_time(int hour, int minute, char *buf, size_t cap);

/* {"error":"<msg>"} */
size_t server_json_error(const char *msg, char *buf, size_t cap);

/* Shortest of %.3f without trailing zeros, at least one decimal:
 * 21.5 -> "21.5", 21 -> "21.0", 21.4375 -> "21.438". */
void server_format_temp(float t, char *buf, size_t cap);

/* JSON string escape (no quotes added); always NUL-terminated. Returns
 * false if it had to truncate. */
bool server_json_escape(const char *in, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* SERVER_CORE_H_ */
