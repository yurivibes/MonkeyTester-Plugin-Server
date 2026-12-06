/*
 * mt_control.c — serial test-control protocol (MT control, proto 4), server
 * flavour. Adapted from the Esp32-Sensor firmware; see
 * docs/mt-control.md for the protocol, mt_rules.c for the rule language,
 * http_server.c for how rules are applied to requests, mt_config.c /
 * netcfg.c for the network settings (`config get`, read-only) and
 * mqtt_feed.c for how the `mqtt` directives shape the live feed.
 *
 * Compiled into every build, but the body only exists with
 * CONFIG_MT_CONTROL=y (on in the flake's `…-test` packages).
 *
 * A FreeRTOS task reads the console UART line by line. Lines starting
 * with "@mt " are requests:
 *
 *   @mt <id> <command> [args...]
 *
 * and get exactly one reply line, `@mt <id> ok <json>` or
 * `@mt <id> err {"error":"..."}`. Each output line is written with a
 * single fputs() under the stdout lock and then flushed, so it can never
 * be interleaved with an ESP_LOG line.
 */

#include "mt_control.h"

#if CONFIG_MT_CONTROL

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"

#include "mt_config.h"
#include "netcfg.h"
#include "mqtt_broker.h"
#include "mqtt_feed.h"
#include "server.h"
#include "server_core.h"
#include "wifi.h"

#if !CONFIG_ESP_CONSOLE_UART
#error "MT_CONTROL needs the console on a UART (ESP_CONSOLE_UART_DEFAULT/CUSTOM)"
#endif

#define MT_UART        CONFIG_ESP_CONSOLE_UART_NUM
#define MT_PROTO       4
#define MT_LINE_MAX    320  /* request line limit (without the newline): room for
                             * `rule mqtt payload <63-byte topic> <200-byte body>` */
#define MT_OUT_MAX     1024 /* reply line buffer (`config get` with long SSIDs) */
#define MT_ID_MAX      16

static const char *TAG = "mt";

/* ─────────────────────────── state ─────────────────────────── */

static mt_rules_t   s_rules;
static bool         s_wifi_off;
static bool         s_mqtt_off;          /* `mqtt off` */
static bool         s_mqtt_publish_off;  /* `mqtt publish off` */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

bool mt_http_rule(mt_method_t method, const char *uri, mt_rule_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    bool found = mt_rules_take(&s_rules, method, uri, out);
    taskEXIT_CRITICAL(&s_mux);
    return found;
}

bool mt_wifi_off(void)
{
    taskENTER_CRITICAL(&s_mux);
    bool v = s_wifi_off;
    taskEXIT_CRITICAL(&s_mux);
    return v;
}

static int mt_rule_count(void)
{
    taskENTER_CRITICAL(&s_mux);
    int n = mt_rules_count(&s_rules);
    taskEXIT_CRITICAL(&s_mux);
    return n;
}

static bool mt_mqtt_off(void)
{
    taskENTER_CRITICAL(&s_mux);
    bool v = s_mqtt_off;
    taskEXIT_CRITICAL(&s_mux);
    return v;
}

bool mt_mqtt_publish_on(void)
{
    taskENTER_CRITICAL(&s_mux);
    bool v = !s_mqtt_publish_off;
    taskEXIT_CRITICAL(&s_mux);
    return v;
}

bool mt_mqtt_override(const char *topic, char *body)
{
    taskENTER_CRITICAL(&s_mux);
    const mt_mqtt_payload_t *p = mt_mqtt_payload_find(&s_rules, topic);
    if (p != NULL) {
        strcpy(body, p->body);
    }
    taskEXIT_CRITICAL(&s_mux);
    return p != NULL;
}

bool mt_mqtt_has_override(const char *topic)
{
    taskENTER_CRITICAL(&s_mux);
    bool has = mt_mqtt_payload_find(&s_rules, topic) != NULL;
    taskEXIT_CRITICAL(&s_mux);
    return has;
}

bool mt_mqtt_sequence_take(float *v)
{
    taskENTER_CRITICAL(&s_mux);
    bool has = mt_mqtt_sequence_next(&s_rules, v);
    taskEXIT_CRITICAL(&s_mux);
    return has;
}

int mt_mqtt_override_topics(char (*topics)[MT_TOPIC_MAX], int max)
{
    taskENTER_CRITICAL(&s_mux);
    int n = 0;
    for (int i = 0; i < s_rules.mp_n && n < max; i++) {
        strcpy(topics[n++], s_rules.mp[i].topic);
    }
    taskEXIT_CRITICAL(&s_mux);
    return n;
}

/* ─────────────────────────── output ─────────────────────────── */

static void mt_emit(const char *id, const char *kind, const char *json)
{
    char line[MT_OUT_MAX];
    int n = snprintf(line, sizeof(line), "@mt %s %s %s\n", id, kind, json);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof(line)) {
        /* Never emit a half line: keep the newline. */
        line[sizeof(line) - 2] = '\n';
        line[sizeof(line) - 1] = '\0';
    }
    flockfile(stdout);
    fputs(line, stdout);
    fflush(stdout);
    funlockfile(stdout);
}

static void mt_reply_err(const char *id, const char *msg)
{
    char json[128];
    server_json_error(msg, json, sizeof(json));
    mt_emit(id, "err", json);
}

static void mt_reply_rules(const char *id)
{
    char json[24];
    snprintf(json, sizeof(json), "{\"rules\":%d}", mt_rule_count());
    mt_emit(id, "ok", json);
}

/* The status object (docs/mt-control.md, "Status object"). */
static void mt_status_json(char *out, size_t max)
{
    char ip[16];
    wifi_get_sta_ip(ip, sizeof(ip));
    char ssid[66];
    server_json_escape(wifi_ssid(), ssid, sizeof(ssid));

    snprintf(out, max,
             "{\"proto\":%d,\"role\":\"server\",\"device\":\"%s\",\"mac\":\"%s\","
             "\"ip\":\"%s\",\"ssid\":\"%s\",\"rules\":%d,\"sensors\":%d,"
             "\"time_synced\":%s,\"wifi\":\"%s\",\"ip_mode\":\"%s\",\"mqtt\":\"%s\","
             "\"mqtt_publish\":\"%s\",\"mqtt_port\":%u,\"mqtt_clients\":%d,"
             "\"mqtt_state\":\"%s\"}",
             MT_PROTO, server_device_name(), server_mac_str(), ip, ssid,
             mt_rule_count(), server_sensor_count(),
             server_time_synced() ? "true" : "false",
             mt_wifi_off() ? "off" : "on",
             wifi_static_ip() ? "static" : "dhcp",
             mt_mqtt_off() ? "off" : "on",
             mt_mqtt_publish_on() ? "on" : "off",
             (unsigned)mqtt_broker_port(), mqtt_broker_client_count(),
             mqtt_broker_port() ? "listening" : "error: broker not running");
}

/* ─────────────────────────── directives ─────────────────────────── */

static void mt_set_wifi(bool on)
{
    taskENTER_CRITICAL(&s_mux);
    bool was_off = s_wifi_off;
    s_wifi_off = !on;
    taskEXIT_CRITICAL(&s_mux);

    if (!on && !was_off) {
        /* The flag is set first so the Wi-Fi watchdog does not reconnect.
         * MQTT goes down with the network (the directives keep their
         * state): the clients' connections are closed. */
        esp_wifi_disconnect();
        mqtt_broker_drop_clients();
    } else if (on && was_off) {
        esp_wifi_connect();
    }
}

/* `mqtt …` (docs/mt-control.md, "MQTT"). Returns false with *err set. */
static bool mt_apply_mqtt(const mt_mqtt_line_t *m, const char **err)
{
    bool ok = true, changed = false;
    switch (m->op) {
    case MT_MQTT_ON:
        taskENTER_CRITICAL(&s_mux);
        s_mqtt_off = !m->on;
        taskEXIT_CRITICAL(&s_mux);
        mqtt_broker_set_accepting(m->on);
        break;
    case MT_MQTT_PUBLISH:
        taskENTER_CRITICAL(&s_mux);
        changed = s_mqtt_publish_off == m->on;
        s_mqtt_publish_off = !m->on;
        taskEXIT_CRITICAL(&s_mux);
        if (m->on && changed) {
            mqtt_feed_publish_all(); /* every topic, now */
        }
        break;
    case MT_MQTT_PAYLOAD:
        taskENTER_CRITICAL(&s_mux);
        ok = mt_mqtt_payload_set(&s_rules, m->topic, m->body, err);
        taskEXIT_CRITICAL(&s_mux);
        if (ok) {
            mqtt_feed_republish(m->topic); /* at once (unless publish is off) */
        }
        break;
    case MT_MQTT_PAYLOAD_NORMAL:
        taskENTER_CRITICAL(&s_mux);
        changed = mt_mqtt_payload_remove(&s_rules, m->topic);
        taskEXIT_CRITICAL(&s_mux);
        if (changed) {
            mqtt_feed_republish(m->topic); /* the real payload again */
        }
        break;
    case MT_MQTT_SEQUENCE:
        taskENTER_CRITICAL(&s_mux);
        ok = mt_mqtt_sequence_set(&s_rules, m->seq, m->seq_n, err);
        taskEXIT_CRITICAL(&s_mux);
        break;
    case MT_MQTT_SEQUENCE_NORMAL:
        taskENTER_CRITICAL(&s_mux);
        changed = mt_mqtt_sequence_clear(&s_rules);
        taskEXIT_CRITICAL(&s_mux);
        if (changed) {
            mqtt_feed_republish_devices();
        }
        break;
    }
    return ok;
}

/* ─────────────────────────── commands ─────────────────────────── */

static void mt_cmd_rule(const char *id, const char *line)
{
    mt_line_t pl;
    const char *err = NULL;
    if (!mt_rule_parse(line, &pl, &err)) {
        mt_reply_err(id, err);
        return;
    }
    switch (pl.kind) {
    case MT_LINE_WIFI:
        mt_set_wifi(pl.on);
        break;
    case MT_LINE_MQTT:
        if (!mt_apply_mqtt(&pl.mqtt, &err)) {
            mt_reply_err(id, err);
            return;
        }
        ESP_LOGI(TAG, "rule: %s", line);
        break;
    case MT_LINE_RULE: {
        bool ok = true;
        taskENTER_CRITICAL(&s_mux);
        if (pl.rule.action == MT_ACT_NORMAL) {
            mt_rules_remove(&s_rules, pl.rule.method, pl.rule.path);
        } else {
            ok = mt_rules_add(&s_rules, &pl.rule, &err);
        }
        taskEXIT_CRITICAL(&s_mux);
        if (!ok) {
            mt_reply_err(id, err);
            return;
        }
        ESP_LOGI(TAG, "rule: %s", line);
        break;
    }
    }
    mt_reply_rules(id);
}

static void mt_cmd_clear(void)
{
    /* MQTT: the topics an override touched get their real payload again
     * (all device topics after a sequence, everything after a pause). */
    static char touched[MT_RULES_MAX][MT_TOPIC_MAX];
    int n_touched = mt_mqtt_override_topics(touched, MT_RULES_MAX);
    taskENTER_CRITICAL(&s_mux);
    bool had_seq = s_rules.mseq_on;
    bool was_paused = s_mqtt_publish_off;
    bool was_off = s_mqtt_off;
    mt_rules_clear(&s_rules);
    s_mqtt_publish_off = false;
    s_mqtt_off = false;
    taskEXIT_CRITICAL(&s_mux);
    mt_set_wifi(true);
    if (was_off) {
        mqtt_broker_set_accepting(true);
    }
    if (was_paused) {
        mqtt_feed_publish_all();
    } else {
        for (int i = 0; i < n_touched; i++) {
            mqtt_feed_republish(touched[i]);
        }
        if (had_seq) {
            mqtt_feed_republish_devices();
        }
    }
    ESP_LOGI(TAG, "rules cleared");
}

/* `forget <mac>`: like DELETE /devices/<mac>. */
static void mt_cmd_forget(const char *id, const char *args)
{
    char mac[SERVER_MAC_STR_LEN + 1];
    size_t len = strcspn(args, " \t");
    if (len == 0) {
        mt_reply_err(id, "missing mac");
        return;
    }
    if (args[len + strspn(args + len, " \t")] != '\0') {
        mt_reply_err(id, "unexpected arguments");
        return;
    }
    if (!server_mac_normalize(args, len, mac)) {
        mt_reply_err(id, "bad mac");
        return;
    }
    if (!server_forget(mac)) {
        mt_reply_err(id, "unknown device");
        return;
    }
    char json[40];
    snprintf(json, sizeof(json), "{\"ok\":true,\"sensors\":%d}", server_sensor_count());
    mt_emit(id, "ok", json);
}

/* Split off the next space/tab-delimited word of *pp (NUL-terminating it
 * in place); *pp then points past the following whitespace. */
static char *mt_word(char **pp)
{
    char *p = *pp;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    char *w = p;
    while (*p && *p != ' ' && *p != '\t') {
        p++;
    }
    if (*p) {
        *p++ = '\0';
        while (*p == ' ' || *p == '\t') {
            p++;
        }
    }
    *pp = p;
    return w;
}

/* ─────────────────────────── config ─────────────────────────── */

/* `config get`: the network settings (the build-time values). */
static void mt_cmd_config(const char *id, char *args)
{
    char *p = args;
    const char *sub = mt_word(&p);
    if (strcmp(sub, "get") != 0) {
        mt_reply_err(id, "expected config get");
        return;
    }
    if (*p != '\0') {
        mt_reply_err(id, "unexpected arguments");
        return;
    }
    mt_cfg_values_t v;
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        v.v[k] = netcfg_value((mt_cfg_key_t)k);
    }
    char json[MT_OUT_MAX - 32];
    if (mt_cfg_get_json(&v, json, sizeof(json)) == 0) {
        mt_reply_err(id, "reply too long");
        return;
    }
    mt_emit(id, "ok", json);
}

/* Reply, let the UART drain, then restart. */
static void mt_reboot_after_reply(const char *id)
{
    mt_emit(id, "ok", "{\"rebooting\":true}");
    uart_wait_tx_done(MT_UART, pdMS_TO_TICKS(500));
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

static void mt_dispatch(const char *id, const char *cmd, char *args)
{
    if (strcmp(cmd, "rule") == 0) {
        mt_cmd_rule(id, args);
        return;
    }
    if (strcmp(cmd, "forget") == 0) {
        mt_cmd_forget(id, args);
        return;
    }
    if (strcmp(cmd, "config") == 0) {
        mt_cmd_config(id, args);
        return;
    }
    if (args[0] != '\0') {
        bool known = strcmp(cmd, "ping") == 0 || strcmp(cmd, "status") == 0 ||
                     strcmp(cmd, "clear") == 0 || strcmp(cmd, "reboot") == 0 ||
                     strcmp(cmd, "factory-reset") == 0;
        mt_reply_err(id, known ? "unexpected arguments" : "unknown command");
        return;
    }

    if (strcmp(cmd, "ping") == 0) {
        char json[16];
        snprintf(json, sizeof(json), "{\"proto\":%d}", MT_PROTO);
        mt_emit(id, "ok", json);
    } else if (strcmp(cmd, "status") == 0) {
        char json[MT_OUT_MAX - 32];
        mt_status_json(json, sizeof(json));
        mt_emit(id, "ok", json);
    } else if (strcmp(cmd, "clear") == 0) {
        mt_cmd_clear();
        mt_reply_rules(id);
    } else if (strcmp(cmd, "reboot") == 0) {
        mt_reboot_after_reply(id);
    } else if (strcmp(cmd, "factory-reset") == 0) {
        /* Registry (NVS) + history. */
        if (server_factory_reset() != ESP_OK) {
            mt_reply_err(id, "nvs erase failed");
            return;
        }
        mt_reboot_after_reply(id);
    } else {
        mt_reply_err(id, "unknown command");
    }
}

static bool mt_valid_id(const char *id)
{
    size_t n = strlen(id);
    if (n < 1 || n > MT_ID_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!(isalnum(c) || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

static void mt_handle_line(char *buf, bool too_long)
{
    if (strncmp(buf, "@mt ", 4) != 0) {
        return; /* not for us */
    }
    char *p = buf + 4;
    const char *id = mt_word(&p);
    if (!mt_valid_id(id)) {
        mt_reply_err("-", "bad id");
        return;
    }
    if (too_long) {
        mt_reply_err(id, "line too long");
        return;
    }
    const char *cmd = mt_word(&p);
    if (cmd[0] == '\0') {
        mt_reply_err(id, "missing command");
        return;
    }
    mt_dispatch(id, cmd, p);
}

static void mt_task(void *arg)
{
    char line[MT_LINE_MAX + 1];
    size_t len = 0;
    bool too_long = false;
    uint8_t rx[64];

    /* The ready line comes from this task (not app_main's small stack):
     * the status buffers are ~2 KB. */
    {
        char json[MT_OUT_MAX - 32];
        mt_status_json(json, sizeof(json));
        mt_emit("-", "ready", json);
    }

    for (;;) {
        int n = uart_read_bytes(MT_UART, rx, sizeof(rx), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; i++) {
            char c = (char)rx[i];
            if (c == '\n') {
                if (len > 0 && line[len - 1] == '\r') {
                    len--;
                }
                line[len] = '\0';
                mt_handle_line(line, too_long);
                len = 0;
                too_long = false;
            } else if (len < MT_LINE_MAX) {
                line[len++] = c;
            } else {
                too_long = true; /* keep the start (for the id), drop the rest */
            }
        }
    }
}

void mt_control_start(void)
{
    if (!uart_is_driver_installed(MT_UART)) {
        /* RX only: stdout keeps using the VFS console path. */
        esp_err_t err = uart_driver_install(MT_UART, 1024, 0, 0, NULL, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "uart_driver_install(%d) failed: %s",
                     MT_UART, esp_err_to_name(err));
            return;
        }
    }
    if (xTaskCreate(&mt_task, "mt_control", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to start mt_control task");
        return;
    }
    ESP_LOGI(TAG, "MT control (proto %d, role server) listening on UART%d",
             MT_PROTO, MT_UART);
}

#endif /* CONFIG_MT_CONTROL */