/*
 * server.c — the registry on the device: server_core.c behind a mutex, NVS
 * persistence (namespace "serverreg", one blob per sensor), identity and the
 * SNTP clock. docs/server-protocol.md sections 2-4.
 *
 * NVS: written immediately when a sensor registers and at most once per
 * minute per sensor afterwards (server_core decides); erased on forget,
 * eviction and factory reset. History is RAM only.
 *
 * Every registry change is passed on to the MQTT live feed
 * (mqtt_feed_device_changed) after the registry lock is released. The feed
 * exists in test builds only (CONFIG_MT_CONTROL); release builds compile
 * those calls to no-ops.
 */

#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "nvs.h"

#include "mqtt_broker.h"
#include "mqtt_feed.h"
#include "wifi.h"

static const char *TAG = "server";

#define SERVER_NVS_NS "serverreg"

static server_registry_t    s_reg;      /* ~26 KB, .bss */
static SemaphoreHandle_t s_lock;
static char              s_device[24] = "tsserver-000000";
static char              s_mac[SERVER_MAC_STR_LEN + 1] = "00:00:00:00:00:00";
static volatile bool     s_time_synced;

static void lock(void)   { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

/* ─────────────────────────── identity / time ─────────────────────────── */

void server_set_identity(const uint8_t mac[6])
{
    snprintf(s_device, sizeof(s_device), "tsserver-%02x%02x%02x",
             mac[3], mac[4], mac[5]);
    snprintf(s_mac, sizeof(s_mac), MACSTR,
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

const char *server_device_name(void) { return s_device; }
const char *server_mac_str(void)     { return s_mac; }

const char *server_fw_version(void)
{
    return esp_app_get_description()->version;
}

static void on_time_sync(struct timeval *tv)
{
    if (!s_time_synced) {
        ESP_LOGI(TAG, "time synced (SNTP %s): %lld", CONFIG_SERVER_SNTP_SERVER,
                 (long long)tv->tv_sec);
    }
    s_time_synced = true;
}

void server_time_start(void)
{
#if CONFIG_MT_CONTROL
    /* local time for mt/system/time (POSIX TZ string; test builds only,
     * like the MQTT live feed) */
    setenv("TZ", CONFIG_SERVER_TZ, 1);
    tzset();
#endif
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_SERVER_SNTP_SERVER);
    cfg.sync_cb = on_time_sync;
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SNTP init failed: %s", esp_err_to_name(err));
    }
}

bool server_time_synced(void)
{
    return s_time_synced;
}

server_now_t server_now(void)
{
    server_now_t n = { .up_ms = esp_timer_get_time() / 1000, .epoch_ms = 0 };
    if (s_time_synced) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        n.epoch_ms = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    }
    return n;
}

/* ─────────────────────────── NVS ─────────────────────────── */

/* Under the lock. */
static void nvs_put_sensor(int slot, server_now_t now)
{
    server_persist_t rec;
    char key[SERVER_NVS_KEY_MAX];
    server_sensor_to_persist(&s_reg.s[slot], now, &rec);
    server_nvs_key(rec.mac, key);
    nvs_handle_t h;
    esp_err_t err = nvs_open(SERVER_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, key, &rec, sizeof(rec));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err == ESP_OK) {
        server_registry_mark_persisted(&s_reg, slot, now.up_ms);
    } else {
        ESP_LOGW(TAG, "NVS write %s failed: %s", key, esp_err_to_name(err));
    }
}

static void nvs_del_sensor(const char *mac)
{
    char key[SERVER_NVS_KEY_MAX];
    server_nvs_key(mac, key);
    nvs_handle_t h;
    if (nvs_open(SERVER_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_OK) {
        nvs_commit(h);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "NVS erase %s failed: %s", key, esp_err_to_name(err));
    }
    nvs_close(h);
}

static void nvs_load(void)
{
    nvs_handle_t h;
    if (nvs_open(SERVER_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return; /* nothing stored yet */
    }
    nvs_iterator_t it = NULL;
    esp_err_t err = nvs_entry_find(NVS_DEFAULT_PART_NAME, SERVER_NVS_NS,
                                   NVS_TYPE_BLOB, &it);
    int n = 0;
    while (err == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        server_persist_t rec;
        size_t len = sizeof(rec);
        if (nvs_get_blob(h, info.key, &rec, &len) == ESP_OK &&
            len == sizeof(rec) && server_registry_restore(&s_reg, &rec)) {
            n++;
        } else {
            ESP_LOGW(TAG, "ignoring NVS record %s", info.key);
        }
        err = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    nvs_close(h);
    ESP_LOGI(TAG, "registry: %d sensor(s) restored from NVS", n);
}

void server_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    server_registry_clear(&s_reg);
    lock();
    nvs_load();
    unlock();
}

/* ─────────────────────────── API ─────────────────────────── */

int server_sensor_count(void)
{
    lock();
    int n = server_registry_count(&s_reg);
    unlock();
    return n;
}

bool server_sensor_known(const char *mac)
{
    lock();
    bool known = server_registry_find(&s_reg, mac) >= 0;
    unlock();
    return known;
}

int server_sensor_list(char (*macs)[SERVER_MAC_STR_LEN + 1], bool *online, int max)
{
    server_now_t now = server_now();
    int n = 0;
    lock();
    for (int i = 0; i < SERVER_MAX_SENSORS && n < max; i++) {
        const server_sensor_t *s = &s_reg.s[i];
        if (!s->used) {
            continue;
        }
        strcpy(macs[n], s->mac);
        if (online != NULL) {
            online[n] = server_sensor_online(s, now);
        }
        n++;
    }
    unlock();
    return n;
}

int server_post_report(const char *body, const float *temp_override,
                    char *resp, size_t cap)
{
    server_report_t rep;
    const char *err = NULL;
    if (!server_report_parse(body, &rep, &err)) {
        ESP_LOGW(TAG, "POST /report rejected: %s", err);
        server_json_error(err, resp, cap);
        return 400;
    }
    if (temp_override != NULL) {
        rep.has_temp = true;
        rep.temperature_c = *temp_override;
        rep.ok = true;
        rep.err = 0;
    }

    server_now_t now = server_now();
    server_report_outcome_t out;
    lock();
    server_report_result_t res = server_registry_report(&s_reg, &rep, now, &out);
    if (res == SERVER_REPORT_STORED) {
        if (out.evicted) {
            nvs_del_sensor(out.evicted_mac);
        }
        if (out.persist) {
            nvs_put_sensor(out.slot, now);
        }
    }
    unlock();

    if (res == SERVER_REPORT_FULL) {
        ESP_LOGW(TAG, "registry full (all %d online): refused %s",
                 SERVER_MAX_SENSORS, rep.mac);
        server_json_error("registry full", resp, cap);
        return 507;
    }
    if (out.evicted) {
        ESP_LOGI(TAG, "evicted %s (offline longest) for %s",
                 out.evicted_mac, rep.mac);
        mqtt_feed_device_changed(out.evicted_mac); /* clears its topic */
    }
    mqtt_feed_device_changed(rep.mac);
    if (out.registered) {
        ESP_LOGI(TAG, "registered %s (%s, %s)", rep.mac, rep.device, rep.ip);
    }
    snprintf(resp, cap, "{\"ok\":true}");
    return 200;
}

char *server_devices_json(const float *temp_override, size_t *len)
{
    char *buf = malloc(SERVER_JSON_DEVICES_MAX);
    if (buf == NULL) {
        return NULL;
    }
    server_now_t now = server_now();
    lock();
    *len = server_json_devices(&s_reg, now, temp_override, buf, SERVER_JSON_DEVICES_MAX);
    unlock();
    if (*len == 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

int server_device_json(const char *mac, bool history, const float *temp_override,
                    char **out, size_t *len)
{
    size_t cap = history ? SERVER_JSON_HISTORY_MAX : SERVER_JSON_DEVICE_MAX;
    char *buf = malloc(cap);
    if (buf == NULL) {
        return 500;
    }
    server_now_t now = server_now();
    lock();
    int slot = server_registry_find(&s_reg, mac);
    size_t n = 0;
    if (slot >= 0) {
        const server_sensor_t *s = &s_reg.s[slot];
        n = history ? server_json_history(s, now, temp_override, buf, cap)
                    : server_json_device(s, now, temp_override, buf, cap);
    }
    unlock();
    if (slot < 0) {
        *len = server_json_error("unknown device", buf, cap);
        *out = buf;
        return 404;
    }
    if (n == 0) {
        free(buf);
        return 500;
    }
    *out = buf;
    *len = n;
    return 200;
}

size_t server_info_json(char *buf, size_t cap)
{
    char ip[16];
    wifi_get_sta_ip(ip, sizeof(ip));
    server_info_t info = {
        .device      = s_device,
        .mac         = s_mac,
        .fw          = server_fw_version(),
        .ip          = ip,
        .time_synced = s_time_synced,
        .sensors     = server_sensor_count(),
#if CONFIG_MT_CONTROL
        .mqtt_port   = mqtt_broker_port(),
#else
        .mqtt_port   = -1, /* no broker in release builds: no "mqtt" field */
#endif
    };
    return server_json_info(&info, buf, cap);
}

bool server_forget(const char *mac)
{
    lock();
    bool ok = server_registry_forget(&s_reg, mac);
    if (ok) {
        nvs_del_sensor(mac);
    }
    unlock();
    if (ok) {
        ESP_LOGI(TAG, "forgot %s", mac);
        mqtt_feed_device_changed(mac); /* clears its topic */
    }
    return ok;
}

esp_err_t server_factory_reset(void)
{
#if CONFIG_MT_CONTROL
    char macs[SERVER_MAX_SENSORS][SERVER_MAC_STR_LEN + 1];
    int n = server_sensor_list(macs, NULL, SERVER_MAX_SENSORS);
#endif
    lock();
    server_registry_clear(&s_reg);
    nvs_handle_t h;
    esp_err_t err = nvs_open(SERVER_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    unlock();
    ESP_LOGW(TAG, "factory reset: registry erased (%s)", esp_err_to_name(err));
#if CONFIG_MT_CONTROL
    for (int i = 0; i < n; i++) {
        mqtt_feed_device_changed(macs[i]); /* clears the retained topics */
    }
#endif
    return err;
}
