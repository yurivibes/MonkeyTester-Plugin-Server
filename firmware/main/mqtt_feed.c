/*
 * mqtt_feed.c — the live feed on the embedded broker. See mqtt_feed.h and
 * docs/server-protocol.md section 4a; the MT `mqtt` directives that act on
 * it are in mt_control.c (docs/mt-control.md, "MQTT").
 *
 * Every publish goes through out(): `mqtt publish off` drops it, a
 * `payload` override replaces it. A device topic consults the override
 * before it takes a `sequence` value, so an override wins and does not use
 * one up. Real payloads are rebuilt from the registry each time (nothing
 * is cached but the last published info JSON and each sensor's last
 * published `online`).
 *
 * s_lock (recursive) serialises the feed: the httpd task (reports,
 * forgets), mt_control (directives) and the ticker. Lock order: feed ->
 * server registry / mt_control / broker; none of those call back in while
 * holding their own lock.
 */

#include "mqtt_feed.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"

#include "mqtt_broker.h"
#include "mt_control.h"
#include "server.h"
#include "server_core.h"
#include "wifi.h"

static const char *TAG = "feed";

#define OVERRIDE_OUT_MAX 512  /* an expanded override (200-byte body + placeholders) */

static SemaphoreHandle_t s_lock;
static char   s_last_info[SERVER_JSON_INFO_MAX];
static size_t s_last_info_len;   /* 0 = never published */

typedef struct {
    char mac[SERVER_MAC_STR_LEN + 1];
    bool online;
} published_t;
static published_t s_pub[SERVER_MAX_SENSORS];

static void lock(void)   { xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGiveRecursive(s_lock); }

/* ─────────────────────────── out ─────────────────────────── */

/* Publish topic as the directives say: nothing while publishing is off,
 * the override when there is one, else the real payload. */
static void out(const char *topic, const char *real, size_t real_len)
{
    char body[MT_RULE_BODY_MAX + 1];
    bool has = mt_mqtt_override(topic, body);
    char ip[16] = "";
    if (has) {
        wifi_get_sta_ip(ip, sizeof(ip));
    }
    mt_vars_t vars = {
        .device = server_device_name(),
        .mac    = server_mac_str(),
        .ip     = ip,
        .ts_ms  = (long long)server_now().epoch_ms,
    };
    static char expanded[OVERRIDE_OUT_MAX]; /* under s_lock */
    const char *p;
    size_t n;
    /* mt_rules.c (host-tested): publish off -> nothing, override, else real.
     * An override goes out whatever the clock says (time_synced false
     * included), like the fake server's. */
    if (mt_mqtt_select(mt_mqtt_publish_on(), has ? body : NULL, real, real_len,
                       &vars, expanded, sizeof(expanded), &p, &n)) {
        mqtt_broker_publish(topic, p, n);
    }
}

/* ─────────────────────────── topics (lock held) ─────────────────────────── */

static void track_online(const char *mac, bool known, bool online)
{
    int free_slot = -1;
    for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
        if (s_pub[i].mac[0] != '\0' && strcmp(s_pub[i].mac, mac) == 0) {
            if (known) {
                s_pub[i].online = online;
            } else {
                s_pub[i].mac[0] = '\0';
            }
            return;
        }
        if (s_pub[i].mac[0] == '\0' && free_slot < 0) {
            free_slot = i;
        }
    }
    if (known && free_slot >= 0) {
        strcpy(s_pub[free_slot].mac, mac);
        s_pub[free_slot].online = online;
    }
}

static void publish_device(const char *mac)
{
    char topic[MQTT_BROKER_TOPIC_MAX];
    snprintf(topic, sizeof(topic), MQTT_TOPIC_DEVICE "%s", mac);

    /* An override wins over a sequence (and does not use a value up). */
    float v;
    const float *ovr = NULL;
    if (mt_mqtt_publish_on() && !mt_mqtt_has_override(topic) &&
        server_sensor_known(mac) && mt_mqtt_sequence_take(&v)) {
        ovr = &v;
    }
    char *json = NULL;
    size_t len = 0;
    int status = server_device_json(mac, false, ovr, &json, &len);
    if (status == 200) {
        track_online(mac, true, strstr(json, "\"online\":true") != NULL);
        out(topic, json, len);
    } else {
        track_online(mac, false, false);
        out(topic, "", 0); /* gone: clear the retained message */
    }
    free(json);
}

static void publish_time(void)
{
    char real[SERVER_JSON_TIME_MAX];
    size_t len = 0;
    if (server_time_synced()) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        len = server_json_time(tm.tm_hour, tm.tm_min, real, sizeof(real));
    }
    out(MQTT_TOPIC_TIME, real, len); /* not synced: empty (clears it) */
}

/* force: publish even if unchanged (start, publish on, override change). */
static void publish_info(bool force)
{
    char real[SERVER_JSON_INFO_MAX];
    size_t len = server_info_json(real, sizeof(real));
    if (len == 0) {
        return;
    }
    if (!force && len == s_last_info_len && memcmp(real, s_last_info, len) == 0) {
        return;
    }
    memcpy(s_last_info, real, len);
    s_last_info_len = len;
    out(MQTT_TOPIC_INFO, real, len);
}

static void republish_locked(const char *topic)
{
    if (strcmp(topic, MQTT_TOPIC_INFO) == 0) {
        publish_info(true);
    } else if (strcmp(topic, MQTT_TOPIC_TIME) == 0) {
        publish_time();
    } else if (strncmp(topic, MQTT_TOPIC_DEVICE, sizeof(MQTT_TOPIC_DEVICE) - 1) == 0) {
        publish_device(topic + sizeof(MQTT_TOPIC_DEVICE) - 1);
    }
}

static void republish_devices_locked(void)
{
    char macs[SERVER_MAX_SENSORS][SERVER_MAC_STR_LEN + 1];
    int n = server_sensor_list(macs, NULL, SERVER_MAX_SENSORS);
    for (int i = 0; i < n; i++) {
        publish_device(macs[i]);
    }
}

/* Is a retained topic still backed by real data or an override? */
static bool topic_live(const char *topic)
{
    if (mt_mqtt_has_override(topic) || strcmp(topic, MQTT_TOPIC_INFO) == 0) {
        return true;
    }
    if (strcmp(topic, MQTT_TOPIC_TIME) == 0) {
        return server_time_synced();
    }
    if (strncmp(topic, MQTT_TOPIC_DEVICE, sizeof(MQTT_TOPIC_DEVICE) - 1) == 0) {
        return server_sensor_known(topic + sizeof(MQTT_TOPIC_DEVICE) - 1);
    }
    return false;
}

static void publish_all_locked(void)
{
    if (!mt_mqtt_publish_on()) {
        return;
    }
    publish_info(true);
    if (server_time_synced() || mt_mqtt_has_override(MQTT_TOPIC_TIME)) {
        publish_time();
    }
    republish_devices_locked();
    /* overrides for topics the server has no data for (a mac it never saw) */
    static char topics[MT_RULES_MAX][MT_TOPIC_MAX];
    int n = mt_mqtt_override_topics(topics, MT_RULES_MAX);
    for (int i = 0; i < n; i++) {
        if (strncmp(topics[i], MQTT_TOPIC_DEVICE, sizeof(MQTT_TOPIC_DEVICE) - 1) == 0 &&
            !server_sensor_known(topics[i] + sizeof(MQTT_TOPIC_DEVICE) - 1)) {
            out(topics[i], "", 0);
        }
    }
    /* retained topics that went away while publishing was paused */
    static char ret[MQTT_BROKER_RETAINED_MAX][MQTT_BROKER_TOPIC_MAX];
    n = mqtt_broker_retained_topics(ret, MQTT_BROKER_RETAINED_MAX);
    for (int i = 0; i < n; i++) {
        if (!topic_live(ret[i])) {
            mqtt_broker_publish(ret[i], "", 0);
        }
    }
}

/* Every second: time, info changes, sensors that went offline. */
static void tick(void)
{
    if (server_time_synced() || mt_mqtt_has_override(MQTT_TOPIC_TIME)) {
        publish_time();
    }
    publish_info(false);

    char macs[SERVER_MAX_SENSORS][SERVER_MAC_STR_LEN + 1];
    bool online[SERVER_MAX_SENSORS];
    int n = server_sensor_list(macs, online, SERVER_MAX_SENSORS);
    for (int i = 0; i < n; i++) {
        if (online[i]) {
            continue;
        }
        for (int k = 0; k < SERVER_MAX_SENSORS; k++) {
            if (s_pub[k].online && strcmp(s_pub[k].mac, macs[i]) == 0) {
                publish_device(macs[i]); /* online turned false */
                break;
            }
        }
    }
}

static void ticker_task(void *arg)
{
    for (;;) {
        TickType_t wait = pdMS_TO_TICKS(1000);
        if (server_time_synced()) {
            /* wake just after the next second boundary */
            struct timeval tv;
            gettimeofday(&tv, NULL);
            wait = pdMS_TO_TICKS(1000 - tv.tv_usec / 1000) + 1;
        }
        vTaskDelay(wait);
        lock();
        tick();
        unlock();
    }
}

/* ─────────────────────────── API ─────────────────────────── */

void mqtt_feed_start(void)
{
    s_lock = xSemaphoreCreateRecursiveMutex();
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "out of memory");
        return;
    }
    if (mqtt_broker_start(CONFIG_SERVER_MQTT_PORT, CONFIG_SERVER_MQTT_MAX_CLIENTS) != ESP_OK) {
        ESP_LOGE(TAG, "MQTT broker not running: no live feed");
        return;
    }
    lock();
    publish_all_locked();
    unlock();
    if (xTaskCreate(&ticker_task, "mqtt_feed", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the feed ticker");
    }
    ESP_LOGI(TAG, "live feed on mt/system/info, mt/system/time, mt/device/<mac> "
                  "(time zone %s)", CONFIG_SERVER_TZ);
}

void mqtt_feed_device_changed(const char *mac)
{
    if (s_lock == NULL || mqtt_broker_port() == 0) {
        return;
    }
    lock();
    publish_device(mac);
    publish_info(false);
    unlock();
}

void mqtt_feed_republish(const char *topic)
{
    if (s_lock == NULL || mqtt_broker_port() == 0) {
        return;
    }
    lock();
    republish_locked(topic);
    unlock();
}

void mqtt_feed_republish_devices(void)
{
    if (s_lock == NULL || mqtt_broker_port() == 0) {
        return;
    }
    lock();
    republish_devices_locked();
    unlock();
}

void mqtt_feed_publish_all(void)
{
    if (s_lock == NULL || mqtt_broker_port() == 0) {
        return;
    }
    lock();
    publish_all_locked();
    unlock();
}
