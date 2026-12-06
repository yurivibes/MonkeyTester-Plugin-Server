/*
 * test_server_core.c — host unit tests for the server's pure logic
 * (main/server_core.c, docs/server-protocol.md sections 2-4).
 *
 *   test/host/run.sh
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server_core.h"

static int s_checks = 0;
static int s_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        s_checks++;                                                       \
        if (!(cond)) {                                                    \
            s_failures++;                                                 \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                 \
    } while (0)

#define CHECK_EQ_INT(got, want)                                           \
    do {                                                                  \
        s_checks++;                                                       \
        long long _g = (long long)(got);                                  \
        long long _w = (long long)(want);                                 \
        if (_g != _w) {                                                   \
            s_failures++;                                                 \
            printf("FAIL %s:%d  %s = %lld, want %lld\n", __FILE__,        \
                   __LINE__, #got, _g, _w);                               \
        }                                                                 \
    } while (0)

#define CHECK_EQ_STR(got, want)                                           \
    do {                                                                  \
        s_checks++;                                                       \
        const char *_g = (got);                                           \
        const char *_w = (want);                                          \
        if (_g == NULL || strcmp(_g, _w) != 0) {                          \
            s_failures++;                                                 \
            printf("FAIL %s:%d  %s\n   got  %s\n   want %s\n", __FILE__,  \
                   __LINE__, #got, _g ? _g : "(null)", _w);               \
        }                                                                 \
    } while (0)

#define MAC1 "7c:df:a1:a4:8f:44"
#define MAC2 "7c:df:a1:00:00:01"

static const char *report_json(const char *mac, double t, int interval)
{
    static char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"proto\":1,\"mac\":\"%s\",\"device\":\"ts-a1a48f44\","
             "\"ip\":\"192.168.125.6\",\"fw\":\"0.2.0\",\"interval_s\":%d,"
             "\"temperature_c\":%g,\"ok\":true,\"err\":0}",
             mac, interval, t);
    return buf;
}

static server_report_t rep(const char *mac, double t, int interval)
{
    server_report_t r;
    const char *err = NULL;
    s_checks++;
    if (!server_report_parse(report_json(mac, t, interval), &r, &err)) {
        s_failures++;
        printf("FAIL parse report for %s: %s\n", mac, err);
    }
    return r;
}

static const char *bad(const char *json)
{
    server_report_t r;
    const char *err = NULL;
    s_checks++;
    if (server_report_parse(json, &r, &err)) {
        s_failures++;
        printf("FAIL parse(%s) succeeded, want error\n", json);
        return "";
    }
    return err;
}

static server_now_t at(int64_t up_ms, int64_t epoch_ms)
{
    server_now_t n = { up_ms, epoch_ms };
    return n;
}

static server_registry_t s_reg;
static char s_buf[SERVER_JSON_HISTORY_MAX];

/* ─────────────────────────── parse ─────────────────────────── */

static void test_parse(void)
{
    server_report_t r;
    const char *err = NULL;
    CHECK(server_report_parse(
        "{\"proto\":1,\"mac\":\"7c:df:a1:a4:8f:44\",\"device\":\"ts-a1a48f44\","
        "\"ip\":\"192.168.125.6\",\"fw\":\"0.2.0\",\"interval_s\":3,"
        "\"temperature_c\":21.5,\"ok\":true,\"err\":0}", &r, &err));
    CHECK_EQ_STR(r.mac, MAC1);
    CHECK_EQ_STR(r.device, "ts-a1a48f44");
    CHECK_EQ_STR(r.ip, "192.168.125.6");
    CHECK_EQ_STR(r.fw, "0.2.0");
    CHECK_EQ_INT(r.interval_s, 3);
    CHECK(r.has_temp && r.temperature_c == 21.5f);
    CHECK(r.ok);
    CHECK_EQ_INT(r.err, 0);

    /* null reading, failure, whitespace, upper-case mac, unknown fields
     * (incl. nested), escapes. */
    CHECK(server_report_parse(
        " {\n \"mac\" : \"7C:DF:A1:A4:8F:44\", \"proto\" : 1 ,"
        " \"temperature_c\": null, \"ok\": false, \"err\": -3,"
        " \"extra\": {\"a\":[1,2,{\"b\":null}],\"c\":\"x\\\"y\"},"
        " \"device\": \"ts-\\u0041\\n\" } ", &r, &err));
    CHECK_EQ_STR(r.mac, MAC1);
    CHECK(!r.has_temp);
    CHECK(!r.ok);
    CHECK_EQ_INT(r.err, -3);
    CHECK_EQ_STR(r.device, "ts-A\n");
    CHECK_EQ_INT(r.interval_s, 3); /* default */

    /* ok defaults to whether there is a reading. */
    CHECK(server_report_parse("{\"proto\":1,\"mac\":\"" MAC1 "\",\"temperature_c\":-5.25}", &r, &err));
    CHECK(r.ok && r.has_temp && r.temperature_c == -5.25f);
    CHECK(server_report_parse("{\"proto\":1,\"mac\":\"" MAC1 "\"}", &r, &err));
    CHECK(!r.ok && !r.has_temp);

    CHECK_EQ_STR(bad(""), "body is not a JSON object");
    CHECK_EQ_STR(bad("[1]"), "body is not a JSON object");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\""), "invalid json");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\"} x"), "invalid json");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",}"), "invalid json");
    CHECK_EQ_STR(bad("{\"mac\":\"" MAC1 "\"}"), "missing proto");
    CHECK_EQ_STR(bad("{\"proto\":2,\"mac\":\"" MAC1 "\"}"), "unsupported proto");
    CHECK_EQ_STR(bad("{\"proto\":1}"), "missing mac");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"7c-df-a1-a4-8f-44\"}"), "bad mac");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"7c:df:a1:a4:8f\"}"), "bad mac");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"7c:df:a1:a4:8f:4g\"}"), "bad mac");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":5}"), "string field has the wrong type");
    CHECK_EQ_STR(bad("{\"proto\":\"1\",\"mac\":\"" MAC1 "\"}"), "integer field has the wrong type");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"interval_s\":0}"), "bad interval_s");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"interval_s\":2.5}"), "bad interval_s");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"temperature_c\":\"21\"}"), "bad temperature_c");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"temperature_c\":nul}"), "bad temperature_c");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"temperature_c\":1e999}"), "bad temperature_c");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"temperature_c\":01}"), "invalid json");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"ok\":1}"), "ok must be a bool");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"device\":\"0123456789012345678901234567890123\"}"),
                 "string field too long");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"x\":[[[[[[[[[[1]]]]]]]]]]}"), "invalid json");
    CHECK_EQ_STR(bad("{\"proto\":1,\"mac\":\"" MAC1 "\",\"device\":\"a\x01\"}"), "invalid json");

    char mac[18];
    CHECK(server_mac_normalize("AA:BB:CC:DD:EE:FF", 17, mac));
    CHECK_EQ_STR(mac, "aa:bb:cc:dd:ee:ff");
    CHECK(!server_mac_normalize("AA:BB:CC:DD:EE:FF0", 18, mac));
}

/* ─────────────────────────── registry ─────────────────────────── */

static void test_register_online(void)
{
    server_registry_clear(&s_reg);
    server_report_outcome_t o;
    server_report_t r = rep(MAC1, 21.5, 3);

    CHECK_EQ_INT(server_registry_report(&s_reg, &r, at(10000, 0), &o), SERVER_REPORT_STORED);
    CHECK(o.registered && o.persist && !o.evicted);
    CHECK_EQ_INT(server_registry_count(&s_reg), 1);
    server_registry_mark_persisted(&s_reg, o.slot, 10000);

    const server_sensor_t *s = &s_reg.s[o.slot];
    /* Online while younger than max(3 * 3, 15) = 15 s. */
    CHECK(server_sensor_online(s, at(10000 + 14999, 0)));
    CHECK(!server_sensor_online(s, at(10000 + 15000, 0)));
    CHECK_EQ_INT(server_sensor_age_ms(s, at(12500, 0)) / 1000, 2);

    /* interval 10 s -> 30 s. */
    r = rep(MAC1, 21.5, 10);
    server_registry_report(&s_reg, &r, at(20000, 0), &o);
    CHECK(!o.registered && !o.persist); /* < 1 min since the last write */
    CHECK(server_sensor_online(s, at(20000 + 29999, 0)));
    CHECK(!server_sensor_online(s, at(20000 + 30000, 0)));

    /* Persist again once a minute has passed since the last write. */
    server_registry_report(&s_reg, &r, at(69999, 0), &o);
    CHECK(!o.persist);
    server_registry_report(&s_reg, &r, at(70000, 0), &o);
    CHECK(o.persist);

    /* Clock: last_seen_ms 0 until synced, then derived / recorded. */
    CHECK_EQ_INT(server_sensor_last_seen_ms(s, at(70000, 0)), 0);
    CHECK_EQ_INT(server_sensor_last_seen_ms(s, at(72000, 1793920002000LL)), 1793920000000LL);
    server_registry_report(&s_reg, &r, at(73000, 1793920003000LL), &o);
    CHECK_EQ_INT(server_sensor_last_seen_ms(s, at(80000, 1793920010000LL)), 1793920003000LL);

    /* Forget. */
    CHECK(server_registry_forget(&s_reg, MAC1));
    CHECK(!server_registry_forget(&s_reg, MAC1));
    CHECK_EQ_INT(server_registry_count(&s_reg), 0);
    CHECK_EQ_INT(server_registry_find(&s_reg, MAC1), -1);
}

static void mac_n(int i, char *out)
{
    snprintf(out, 18, "02:00:00:00:00:%02x", i);
}

static void test_eviction(void)
{
    server_registry_clear(&s_reg);
    server_report_outcome_t o;
    char mac[18];
    /* 16 sensors, sensor i reports at i seconds. */
    for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
        mac_n(i, mac);
        server_report_t r = rep(mac, 20 + i, 3);
        CHECK_EQ_INT(server_registry_report(&s_reg, &r, at(i * 1000, 0), &o), SERVER_REPORT_STORED);
    }
    CHECK_EQ_INT(server_registry_count(&s_reg), 16);

    /* All online: the 17th gets 507 and nothing changes. */
    mac_n(99, mac);
    server_report_t r17 = rep(mac, 30, 3);
    CHECK_EQ_INT(server_registry_report(&s_reg, &r17, at(14500, 0), &o), SERVER_REPORT_FULL);
    CHECK_EQ_INT(server_registry_find(&s_reg, mac), -1);
    CHECK_EQ_INT(server_registry_count(&s_reg), 16);

    /* Keep everyone but #3 and #7 reporting; #3 went quiet first. */
    for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
        if (i == 3) {
            continue;
        }
        char m[18];
        mac_n(i, m);
        server_report_t r = rep(m, 20, 3);
        server_registry_report(&s_reg, &r, at(i == 7 ? 20000 : 40000, 0), &o);
    }
    /* At 40 s: #3 offline since 3 s, #7 since 20 s; evict #3. */
    CHECK_EQ_INT(server_registry_report(&s_reg, &r17, at(40000, 0), &o), SERVER_REPORT_STORED);
    CHECK(o.evicted && o.registered && o.persist);
    mac_n(3, mac);
    CHECK_EQ_STR(o.evicted_mac, mac);
    CHECK_EQ_INT(server_registry_find(&s_reg, mac), -1);
    mac_n(99, mac);
    CHECK(server_registry_find(&s_reg, mac) >= 0);
    CHECK_EQ_INT(server_registry_count(&s_reg), 16);

    /* A known sensor is never refused, even when full. */
    mac_n(5, mac);
    server_report_t r5 = rep(mac, 21, 3);
    CHECK_EQ_INT(server_registry_report(&s_reg, &r5, at(41000, 0), &o), SERVER_REPORT_STORED);
    CHECK(!o.evicted);
}

/* ─────────────────────────── history ─────────────────────────── */

static void test_history(void)
{
    server_registry_clear(&s_reg);
    server_report_outcome_t o;
    server_report_t r;

    /* Minute 0: 20.0 then 20.5 -> keeps 20.5. Minute 1: a failed read
     * only -> no point. Minute 2: 21.0. */
    r = rep(MAC1, 20.0, 3);
    server_registry_report(&s_reg, &r, at(1000, 0), &o);
    int slot = o.slot;
    r = rep(MAC1, 20.5, 3);
    server_registry_report(&s_reg, &r, at(59000, 0), &o);
    CHECK(server_report_parse("{\"proto\":1,\"mac\":\"" MAC1 "\",\"temperature_c\":null,\"ok\":false,\"err\":2}", &r, NULL));
    server_registry_report(&s_reg, &r, at(61000, 0), &o);
    r = rep(MAC1, 21.0, 3);
    server_registry_report(&s_reg, &r, at(125000, 0), &o);

    const server_sensor_t *s = &s_reg.s[slot];
    CHECK_EQ_INT(server_sensor_history_count(s, at(130000, 0)), 2);
    size_t n = server_json_history(s, at(130000, 0), NULL, s_buf, sizeof(s_buf));
    CHECK(n > 0);
    CHECK_EQ_STR(s_buf,
        "{\"mac\":\"" MAC1 "\",\"interval_s\":60,\"readings\":["
        "{\"ts_ms\":0,\"age_s\":71,\"temperature_c\":20.5},"
        "{\"ts_ms\":0,\"age_s\":5,\"temperature_c\":21.0}]}");

    /* Synced clock: ts_ms = now - age. */
    server_json_history(s, at(130000, 1793920000000LL), NULL, s_buf, sizeof(s_buf));
    CHECK(strstr(s_buf, "{\"ts_ms\":1793919929000,\"age_s\":71,") != NULL);
    CHECK(strstr(s_buf, "{\"ts_ms\":1793919995000,\"age_s\":5,") != NULL);

    /* Sequence override replaces every temperature_c. */
    float ov = 17.0f;
    server_json_history(s, at(130000, 0), &ov, s_buf, sizeof(s_buf));
    CHECK(strstr(s_buf, "20.5") == NULL && strstr(s_buf, "21.0") == NULL);
    CHECK(strstr(s_buf, "\"temperature_c\":17.0}") != NULL);


    /* Fill 4 hours, one reading per minute: only the last 180 remain,
     * oldest first. */
    server_registry_clear(&s_reg);
    for (int m = 0; m < 240; m++) {
        r = rep(MAC1, (double)m / 4.0, 3);
        server_registry_report(&s_reg, &r, at((int64_t)m * 60000 + 30000, 0), &o);
    }
    s = &s_reg.s[o.slot];
    server_now_t now = at(239LL * 60000 + 45000, 0);
    CHECK_EQ_INT(server_sensor_history_count(s, now), 180);
    n = server_json_history(s, now, NULL, s_buf, sizeof(s_buf));
    CHECK(n > 0 && n < sizeof(s_buf));
    /* Oldest kept: minute 60 -> 15.0, newest minute 239 -> 59.75. */
    CHECK(strstr(s_buf, "\"readings\":[{\"ts_ms\":0,\"age_s\":10755,\"temperature_c\":15.0}") != NULL);
    CHECK(strstr(s_buf, "{\"ts_ms\":0,\"age_s\":15,\"temperature_c\":59.75}]}") != NULL);
    int count = 0;
    for (const char *p = s_buf; (p = strstr(p, "ts_ms")) != NULL; p++) {
        count++;
    }
    CHECK_EQ_INT(count, 180);

    /* 3 h later with no reports: everything aged out. */
    CHECK_EQ_INT(server_sensor_history_count(s, at(now.up_ms + 180LL * 60000, 0)), 0);
    server_json_history(s, at(now.up_ms + 180LL * 60000, 0), NULL, s_buf, sizeof(s_buf));
    CHECK_EQ_STR(s_buf, "{\"mac\":\"" MAC1 "\",\"interval_s\":60,\"readings\":[]}");
}

/* ─────────────────────────── JSON ─────────────────────────── */

static void test_json(void)
{
    server_registry_clear(&s_reg);
    server_report_outcome_t o;
    server_report_t r;
    CHECK_EQ_INT(server_json_devices(&s_reg, at(0, 0), NULL, s_buf, sizeof(s_buf)), 2);
    CHECK_EQ_STR(s_buf, "[]");

    r = rep(MAC1, 21.5, 3);
    server_registry_report(&s_reg, &r, at(1000, 0), &o);
    CHECK(server_report_parse("{\"proto\":1,\"mac\":\"" MAC2 "\",\"device\":\"ts-\\\"q\\\"\","
                           "\"temperature_c\":null,\"ok\":false,\"err\":4,\"interval_s\":60}",
                           &r, NULL));
    server_registry_report(&s_reg, &r, at(2000, 0), &o);

    /* Sorted by mac: MAC2 (7c:df:a1:00...) before MAC1 (7c:df:a1:a4...). */
    server_json_devices(&s_reg, at(3000, 0), NULL, s_buf, sizeof(s_buf));
    CHECK_EQ_STR(s_buf,
        "[{\"mac\":\"" MAC2 "\",\"device\":\"ts-\\\"q\\\"\",\"ip\":\"\",\"fw\":\"\","
        "\"online\":true,\"age_s\":1,\"last_seen_ms\":0,\"temperature_c\":null,"
        "\"ok\":false,\"err\":4},"
        "{\"mac\":\"" MAC1 "\",\"device\":\"ts-a1a48f44\",\"ip\":\"192.168.125.6\","
        "\"fw\":\"0.2.0\",\"online\":true,\"age_s\":2,\"last_seen_ms\":0,"
        "\"temperature_c\":21.5,\"ok\":true,\"err\":0}]");

    /* Override: every entry's reading, ok true, err 0. */
    float ov = 18.25f;
    server_json_devices(&s_reg, at(3000, 0), &ov, s_buf, sizeof(s_buf));
    CHECK(strstr(s_buf, "\"temperature_c\":18.25,\"ok\":true,\"err\":0},{") != NULL);
    CHECK(strstr(s_buf, "\"temperature_c\":18.25,\"ok\":true,\"err\":0}]") != NULL);
    CHECK(strstr(s_buf, "null") == NULL);

    int slot = server_registry_find(&s_reg, MAC1);
    server_json_device(&s_reg.s[slot], at(20000, 0), NULL, s_buf, sizeof(s_buf));
    CHECK(strstr(s_buf, "\"online\":false,\"age_s\":19,") != NULL);

    /* Too small a buffer: 0, never a truncated document. */
    char tiny[20];
    CHECK_EQ_INT(server_json_devices(&s_reg, at(3000, 0), NULL, tiny, sizeof(tiny)), 0);
    CHECK_EQ_STR(tiny, "");

    /* 16 sensors with maximal fields fit SERVER_JSON_DEVICES_MAX. */
    server_registry_clear(&s_reg);
    for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
        char m[18];
        mac_n(i, m);
        char body[512];
        snprintf(body, sizeof(body),
                 "{\"proto\":1,\"mac\":\"%s\",\"device\":\"%031d\",\"ip\":\"%039d\","
                 "\"fw\":\"%031d\",\"temperature_c\":-55.0625,\"err\":-2147483647}",
                 m, 0, 0, 0);
        CHECK(server_report_parse(body, &r, NULL));
        server_registry_report(&s_reg, &r, at(1000, 1793920000000LL), &o);
    }
    static char big[SERVER_JSON_DEVICES_MAX];
    CHECK(server_json_devices(&s_reg, at(99999999, 1793999999999LL), NULL, big, sizeof(big)) > 0);
    CHECK(server_json_device(&s_reg.s[0], at(99999999, 1793999999999LL), NULL, big,
                          SERVER_JSON_DEVICE_MAX) > 0);

    server_info_t info = { "tsserver-1a2b3c", "aa:bb:cc:1a:2b:3c", "0.1.0",
                        "192.168.125.20", true, 2, 1883 };
    server_json_info(&info, s_buf, SERVER_JSON_INFO_MAX);
    CHECK_EQ_STR(s_buf,
        "{\"proto\":1,\"role\":\"server\",\"device\":\"tsserver-1a2b3c\","
        "\"mac\":\"aa:bb:cc:1a:2b:3c\",\"fw\":\"0.1.0\",\"ip\":\"192.168.125.20\","
        "\"time_synced\":true,\"sensors\":2,\"mqtt\":1883}");
    info.mqtt_port = 0; /* broker not running */
    server_json_info(&info, s_buf, SERVER_JSON_INFO_MAX);
    CHECK(strstr(s_buf, ",\"mqtt\":0}") != NULL);
    info.mqtt_port = -1; /* release build: no broker, no field */
    server_json_info(&info, s_buf, SERVER_JSON_INFO_MAX);
    CHECK(strstr(s_buf, "mqtt") == NULL);
    CHECK(strstr(s_buf, ",\"sensors\":2}") != NULL);

    /* mt/system/time (server-protocol.md 4a): 12 h, no leading zero, no space */
    char clk[16];
    server_format_clock12(9, 7, clk, sizeof(clk));
    CHECK_EQ_STR(clk, "9:07AM");
    server_format_clock12(22, 22, clk, sizeof(clk));
    CHECK_EQ_STR(clk, "10:22PM");
    server_format_clock12(0, 5, clk, sizeof(clk));
    CHECK_EQ_STR(clk, "12:05AM");
    server_format_clock12(12, 0, clk, sizeof(clk));
    CHECK_EQ_STR(clk, "12:00PM");
    server_format_clock12(23, 59, clk, sizeof(clk));
    CHECK_EQ_STR(clk, "11:59PM");
    CHECK_EQ_INT(server_format_clock12(10, 22, clk, 7), 0); /* too small */
    server_json_time(22, 22, s_buf, SERVER_JSON_TIME_MAX);
    CHECK_EQ_STR(s_buf, "{\"time\":\"10:22PM\"}");
    server_json_error("unknown device", s_buf, 64);
    CHECK_EQ_STR(s_buf, "{\"error\":\"unknown device\"}");

    char t[24];
    server_format_temp(21.5f, t, sizeof(t));
    CHECK_EQ_STR(t, "21.5");
    server_format_temp(21.0f, t, sizeof(t));
    CHECK_EQ_STR(t, "21.0");
    server_format_temp(21.4375f, t, sizeof(t));
    CHECK_EQ_STR(t, "21.438");
    server_format_temp(-0.0001f, t, sizeof(t));
    CHECK_EQ_STR(t, "0.0");
    server_format_temp(-55.0f, t, sizeof(t));
    CHECK_EQ_STR(t, "-55.0");
}

/* ─────────────────────────── NVS record ─────────────────────────── */

static void test_persist(void)
{
    char key[SERVER_NVS_KEY_MAX];
    server_nvs_key(MAC1, key);
    CHECK_EQ_STR(key, "s7cdfa1a48f44");
    CHECK(strlen(key) <= 15);

    server_registry_clear(&s_reg);
    server_report_outcome_t o;
    server_report_t r = rep(MAC1, 22.5, 5);
    server_registry_report(&s_reg, &r, at(5000, 1793920000000LL), &o);
    server_persist_t p;
    server_sensor_to_persist(&s_reg.s[o.slot], at(6000, 1793920001000LL), &p);
    CHECK_EQ_INT(p.version, SERVER_PERSIST_VERSION);
    CHECK_EQ_INT(p.last_seen_ms, 1793920000000LL);
    CHECK_EQ_INT(p.interval_s, 5);

    /* "Reboot": restore into an empty registry. */
    server_registry_clear(&s_reg);
    CHECK(server_registry_restore(&s_reg, &p));
    CHECK(!server_registry_restore(&s_reg, &p)); /* duplicate */
    int slot = server_registry_find(&s_reg, MAC1);
    CHECK(slot >= 0);
    const server_sensor_t *s = &s_reg.s[slot];
    CHECK(!server_sensor_online(s, at(1000, 0)));
    CHECK_EQ_INT(server_sensor_history_count(s, at(1000, 0)), 0);
    /* Unsynced: age = uptime, last_seen_ms 0. Synced: epoch-based. */
    CHECK_EQ_INT(server_sensor_age_ms(s, at(1000, 0)), 1000);
    CHECK_EQ_INT(server_sensor_last_seen_ms(s, at(1000, 0)), 0);
    CHECK_EQ_INT(server_sensor_age_ms(s, at(2000, 1793920100000LL)), 100000);
    CHECK_EQ_INT(server_sensor_last_seen_ms(s, at(2000, 1793920100000LL)), 1793920000000LL);
    server_json_device(s, at(1000, 0), NULL, s_buf, sizeof(s_buf));
    CHECK(strstr(s_buf, "\"device\":\"ts-a1a48f44\"") != NULL);
    CHECK(strstr(s_buf, "\"online\":false") != NULL);
    CHECK(strstr(s_buf, "\"temperature_c\":22.5,\"ok\":true") != NULL);

    /* Restored sensors are evicted first (offline); reporting again makes
     * it online, and it is written again only after a minute. */
    r = rep(MAC1, 23.0, 5);
    server_registry_report(&s_reg, &r, at(30000, 0), &o);
    CHECK(!o.registered && !o.persist);
    CHECK(server_sensor_online(s, at(31000, 0)));
    server_registry_report(&s_reg, &r, at(60000, 0), &o);
    CHECK(o.persist);

    /* Invalid records are refused. */
    server_persist_t q = p;
    q.version = 9;
    CHECK(!server_registry_restore(&s_reg, &q));
    q = p;
    strcpy(q.mac, "nonsense");
    CHECK(!server_registry_restore(&s_reg, &q));
    q = p;
    memset(q.device, 'x', sizeof(q.device));
    strcpy(q.mac, MAC2);
    CHECK(!server_registry_restore(&s_reg, &q));
}

int main(void)
{
    test_parse();
    test_register_online();
    test_eviction();
    test_history();
    test_json();
    test_persist();

    printf("%s: %d checks, %d failures\n",
           s_failures ? "FAILED" : "OK", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
