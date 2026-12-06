/*
 * test_mt_rules.c — host unit tests for the MT control rule language
 * (main/mt_rules.c, docs/mt-control.md "Rule language").
 *
 * Built and run on the host (no ESP-IDF, no hardware):
 *   test/host/run.sh
 */

#include <stdio.h>
#include <string.h>

#include "mt_rules.h"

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
        long _g = (long)(got);                                            \
        long _w = (long)(want);                                           \
        if (_g != _w) {                                                   \
            s_failures++;                                                 \
            printf("FAIL %s:%d  %s = %ld, want %ld\n", __FILE__, __LINE__, \
                   #got, _g, _w);                                         \
        }                                                                 \
    } while (0)

#define CHECK_EQ_STR(got, want)                                           \
    do {                                                                  \
        s_checks++;                                                       \
        const char *_g = (got);                                           \
        const char *_w = (want);                                          \
        if (_g == NULL || strcmp(_g, _w) != 0) {                          \
            s_failures++;                                                 \
            printf("FAIL %s:%d  %s = \"%s\", want \"%s\"\n", __FILE__,    \
                   __LINE__, #got, _g ? _g : "(null)", _w);               \
        }                                                                 \
    } while (0)

/* Parse a line expected to be valid. */
static mt_line_t ok(const char *line)
{
    mt_line_t l;
    const char *err = NULL;
    s_checks++;
    if (!mt_rule_parse(line, &l, &err)) {
        s_failures++;
        printf("FAIL parse(\"%s\") -> err \"%s\"\n", line, err);
    }
    return l;
}

/* Parse a line expected to fail; returns the error message. */
static const char *bad(const char *line)
{
    mt_line_t l;
    const char *err = NULL;
    s_checks++;
    if (mt_rule_parse(line, &l, &err)) {
        s_failures++;
        printf("FAIL parse(\"%s\") succeeded, want error\n", line);
        return "";
    }
    return err;
}

static void test_respond(void)
{
    mt_line_t l = ok("GET /temperature.json -> 500");
    CHECK_EQ_INT(l.kind, MT_LINE_RULE);
    CHECK_EQ_INT(l.rule.method, MT_M_GET);
    CHECK_EQ_INT(l.rule.action, MT_ACT_RESPOND);
    CHECK_EQ_INT(l.rule.status, 500);
    CHECK_EQ_STR(l.rule.path, "/temperature.json");
    CHECK_EQ_STR(l.rule.body, "");

    l = ok("POST /setup -> 200 {\"ok\":true}");
    CHECK_EQ_INT(l.rule.method, MT_M_POST);
    CHECK_EQ_INT(l.rule.status, 200);
    CHECK_EQ_STR(l.rule.body, "{\"ok\":true}");

    /* Body is the rest of the line, inner spaces kept. */
    l = ok("ANY /x  ->   404   not  here ");
    CHECK_EQ_INT(l.rule.method, MT_M_ANY);
    CHECK_EQ_INT(l.rule.status, 404);
    CHECK_EQ_STR(l.rule.body, "not  here ");

    l = ok("\tGET\t/a\t->\t100");
    CHECK_EQ_INT(l.rule.status, 100);
    l = ok("GET /a -> 599");
    CHECK_EQ_INT(l.rule.status, 599);
}

static void test_hang_delay(void)
{
    mt_line_t l = ok("GET /temperature.json -> hang");
    CHECK_EQ_INT(l.rule.action, MT_ACT_HANG);

    l = ok("GET /info.json -> delay 3000 200 {\"device\":\"{device}\"}");
    CHECK_EQ_INT(l.rule.action, MT_ACT_DELAY);
    CHECK_EQ_INT(l.rule.delay_ms, 3000);
    CHECK_EQ_INT(l.rule.status, 200);
    CHECK_EQ_STR(l.rule.body, "{\"device\":\"{device}\"}");

    l = ok("GET /a -> delay 0 204");
    CHECK_EQ_INT(l.rule.delay_ms, 0);
    CHECK_EQ_INT(l.rule.status, 204);
    l = ok("GET /a -> delay 60000 503 busy");
    CHECK_EQ_INT(l.rule.delay_ms, 60000);
    CHECK_EQ_STR(l.rule.body, "busy");
}

static void test_directives(void)
{
    mt_line_t l = ok("wifi off");
    CHECK_EQ_INT(l.kind, MT_LINE_WIFI);
    CHECK(!l.on);
    l = ok("wifi on");
    CHECK(l.on);
    l = ok("wifi on  ");
    CHECK(l.on);
    /* The sensor's directives are not the server's. */
    CHECK_EQ_STR(bad("report off"), "expected GET, POST, DELETE, ANY, wifi or mqtt");
    CHECK_EQ_STR(bad("temp 21.5"), "expected GET, POST, DELETE, ANY, wifi or mqtt");

    CHECK_EQ_STR(bad("wifi"), "expected on or off");
    CHECK_EQ_STR(bad("wifi maybe"), "expected on or off");
    CHECK_EQ_STR(bad("wifi off now"), "unexpected text after on/off");
}

static void test_errors(void)
{
    CHECK_EQ_STR(bad(""), "empty rule");
    CHECK_EQ_STR(bad("   "), "empty rule");
    CHECK_EQ_STR(bad("PUT /a -> 200"), "expected GET, POST, DELETE, ANY, wifi or mqtt");
    CHECK_EQ_STR(bad("get /a -> 200"), "expected GET, POST, DELETE, ANY, wifi or mqtt");
    CHECK_EQ_STR(bad("GET"), "missing path");
    CHECK_EQ_STR(bad("GET a -> 200"), "bad path (must start with /, no query)");
    CHECK_EQ_STR(bad("GET /a?b=1 -> 200"), "bad path (must start with /, no query)");
    CHECK_EQ_STR(bad("GET /a 200"), "expected ->");
    CHECK_EQ_STR(bad("GET /a"), "expected ->");
    CHECK_EQ_STR(bad("GET /a => 200"), "expected ->");
    CHECK_EQ_STR(bad("GET /a ->"), "missing response");
    CHECK_EQ_STR(bad("GET /a -> 99"), "bad status (100-599)");
    CHECK_EQ_STR(bad("GET /a -> 600"), "bad status (100-599)");
    CHECK_EQ_STR(bad("GET /a -> 2x0"), "bad status (100-599)");
    CHECK_EQ_STR(bad("GET /a -> -200"), "bad status (100-599)");
    CHECK_EQ_STR(bad("GET /a -> ok"), "bad status (100-599)");
    CHECK_EQ_STR(bad("GET /a -> hang now"), "unexpected text after hang");
    CHECK_EQ_STR(bad("GET /a -> delay"), "bad delay (0-60000 ms)");
    CHECK_EQ_STR(bad("GET /a -> delay 60001 200"), "bad delay (0-60000 ms)");
    CHECK_EQ_STR(bad("GET /a -> delay 1s 200"), "bad delay (0-60000 ms)");
    CHECK_EQ_STR(bad("GET /a -> delay 10"), "missing status");

    char path[80] = "GET /";
    memset(path + 5, 'p', 63);
    strcpy(path + 68, " -> 200");
    CHECK_EQ_STR(bad(path), "path too long (max 63)");
    strcpy(path + 67, " -> 200");    /* 63-char path: the maximum */
    CHECK_EQ_INT(strlen(ok(path).rule.path), 63);

    char line[300];
    char body[202];
    memset(body, 'b', 200);
    body[200] = '\0';
    snprintf(line, sizeof(line), "GET /a -> 200 %s", body);
    mt_line_t l = ok(line);
    CHECK_EQ_INT(strlen(l.rule.body), 200);
    snprintf(line, sizeof(line), "GET /a -> 200 %sb", body);
    CHECK_EQ_STR(bad(line), "body too long (max 200 bytes)");
}

static mt_rule_t rule(const char *line)
{
    return ok(line).rule;
}

static void test_table(void)
{
    mt_rules_t t;
    const char *err = NULL;
    mt_rules_clear(&t);
    CHECK(mt_rules_find(&t, MT_M_GET, "/a") == NULL);

    mt_rule_t r = rule("GET /a -> 500");
    CHECK(mt_rules_add(&t, &r, &err));
    r = rule("ANY /a -> 418");
    CHECK(mt_rules_add(&t, &r, &err));
    r = rule("POST /setup -> 200 {\"ok\":true}");
    CHECK(mt_rules_add(&t, &r, &err));
    CHECK_EQ_INT(t.n, 3);

    /* Exact method beats ANY; query string ignored. */
    CHECK_EQ_INT(mt_rules_find(&t, MT_M_GET, "/a")->status, 500);
    CHECK_EQ_INT(mt_rules_find(&t, MT_M_GET, "/a?x=1")->status, 500);
    CHECK_EQ_INT(mt_rules_find(&t, MT_M_POST, "/a")->status, 418);
    CHECK(mt_rules_find(&t, MT_M_GET, "/setup") == NULL);
    CHECK(mt_rules_find(&t, MT_M_POST, "/setup") != NULL);
    CHECK(mt_rules_find(&t, MT_M_GET, "/ab") == NULL);
    CHECK(mt_rules_find(&t, MT_M_GET, "/") == NULL);

    /* Same method + path replaces. */
    r = rule("GET /a -> hang");
    CHECK(mt_rules_add(&t, &r, &err));
    CHECK_EQ_INT(t.n, 3);
    CHECK_EQ_INT(mt_rules_find(&t, MT_M_GET, "/a")->action, MT_ACT_HANG);

    /* Limit: 16 rules, replacement still allowed when full. */
    char line[64];
    for (int i = t.n; i < MT_RULES_MAX; i++) {
        snprintf(line, sizeof(line), "GET /r%d -> 200", i);
        r = rule(line);
        CHECK(mt_rules_add(&t, &r, &err));
    }
    CHECK_EQ_INT(t.n, MT_RULES_MAX);
    r = rule("GET /one-too-many -> 200");
    err = NULL;
    CHECK(!mt_rules_add(&t, &r, &err));
    CHECK_EQ_STR(err, "too many rules (max 16)");
    r = rule("GET /a -> 201");
    CHECK(mt_rules_add(&t, &r, &err));
    CHECK_EQ_INT(mt_rules_find(&t, MT_M_GET, "/a")->status, 201);

    mt_rules_clear(&t);
    CHECK_EQ_INT(t.n, 0);
    CHECK(mt_rules_find(&t, MT_M_GET, "/a") == NULL);
}

static void test_expand(void)
{
    mt_vars_t v = { "ts-a1a48f44", "7c:df:a1:a4:8f:44", "192.168.125.80", 12345 };
    char out[256];

    mt_body_expand("{\"device\":\"{device}\",\"macAddress\":\"{mac}\","
                   "\"ts_ms\":{ts_ms},\"ip\":\"{ip}\"}", &v, out, sizeof(out));
    CHECK_EQ_STR(out, "{\"device\":\"ts-a1a48f44\",\"macAddress\":"
                      "\"7c:df:a1:a4:8f:44\",\"ts_ms\":12345,"
                      "\"ip\":\"192.168.125.80\"}");

    mt_body_expand("{unknown} {ip", &v, out, sizeof(out));
    CHECK_EQ_STR(out, "{unknown} {ip");

    mt_vars_t empty = { "d", "m", "", 0 };
    mt_body_expand("ip=[{ip}] ts={ts_ms}", &empty, out, sizeof(out));
    CHECK_EQ_STR(out, "ip=[] ts=0");

    CHECK_EQ_INT(mt_body_expand("", &v, out, sizeof(out)), 0);
    CHECK_EQ_STR(out, "");

    /* Truncation always leaves a terminated string. */
    char small[8];
    size_t n = mt_body_expand("{device}", &v, small, sizeof(small));
    CHECK_EQ_INT(n, 7);
    CHECK_EQ_STR(small, "ts-a1a4");
}

static void test_content_type_status(void)
{
    CHECK_EQ_STR(mt_body_content_type("{\"a\":1}"), "application/json");
    CHECK_EQ_STR(mt_body_content_type("[1]"), "application/json");
    CHECK_EQ_STR(mt_body_content_type("oops"), "text/plain");
    CHECK_EQ_STR(mt_body_content_type(" {}"), "text/plain");
    CHECK_EQ_STR(mt_body_content_type(""), "text/plain");

    char buf[40];
    CHECK_EQ_STR(mt_status_line(500, buf, sizeof(buf)), "500 Internal Server Error");
    CHECK_EQ_STR(mt_status_line(200, buf, sizeof(buf)), "200 OK");
    CHECK_EQ_STR(mt_status_line(299, buf, sizeof(buf)), "299 Status");
}

static void test_normal_removes(void)
{
    mt_line_t pl;
    const char *err = NULL;
    mt_rules_t t;
    mt_rules_clear(&t);

    CHECK(mt_rule_parse("GET /a -> 500", &pl, &err));
    CHECK(mt_rules_add(&t, &pl.rule, &err));
    CHECK(mt_rule_parse("ANY /a -> 503", &pl, &err));
    CHECK(mt_rules_add(&t, &pl.rule, &err));
    CHECK(mt_rule_parse("POST /b -> hang", &pl, &err));
    CHECK(mt_rules_add(&t, &pl.rule, &err));
    CHECK_EQ_INT(t.n, 3);

    CHECK(mt_rule_parse("GET /a -> normal", &pl, &err));
    CHECK_EQ_INT(pl.kind, MT_LINE_RULE);
    CHECK_EQ_INT(pl.rule.action, MT_ACT_NORMAL);
    CHECK_EQ_STR(pl.rule.path, "/a");
    CHECK(mt_rules_remove(&t, pl.rule.method, pl.rule.path));
    CHECK_EQ_INT(t.n, 2);
    /* only GET /a went; the ANY rule for /a now answers GET */
    const mt_rule_t *r = mt_rules_find(&t, MT_M_GET, "/a");
    CHECK(r != NULL && r->status == 503);
    r = mt_rules_find(&t, MT_M_POST, "/b");
    CHECK(r != NULL && r->action == MT_ACT_HANG);
    /* removing again is a no-op */
    CHECK(!mt_rules_remove(&t, MT_M_GET, "/a"));
    CHECK_EQ_INT(t.n, 2);

    CHECK(!mt_rule_parse("GET /a -> normal 200", &pl, &err));
    CHECK_EQ_STR(err, "unexpected text after normal");
}

static void test_sequence(void)
{
    mt_line_t l = ok("GET /temperature.json -> sequence 17 18 19");
    CHECK_EQ_INT(l.kind, MT_LINE_RULE);
    CHECK_EQ_INT(l.rule.action, MT_ACT_SEQUENCE);
    CHECK_EQ_INT(l.rule.status, 200);
    CHECK_EQ_INT(l.rule.seq_n, 3);
    CHECK(l.rule.seq[0] == 17.0f && l.rule.seq[1] == 18.0f && l.rule.seq[2] == 19.0f);
    CHECK_EQ_STR(l.rule.path, "/temperature.json");

    l = ok("ANY /t -> sequence -5.5 0 124.25");
    CHECK_EQ_INT(l.rule.seq_n, 3);
    CHECK(l.rule.seq[0] == -5.5f && l.rule.seq[2] == 124.25f);
    l = ok("GET /t -> sequence 21.5");
    CHECK_EQ_INT(l.rule.seq_n, 1);
    l = ok("GET /t -> sequence 1 2 3 4 5 6 7 8");
    CHECK_EQ_INT(l.rule.seq_n, 8);

    CHECK_EQ_STR(bad("GET /t -> sequence"), "missing sequence values");
    CHECK_EQ_STR(bad("GET /t -> sequence   "), "missing sequence values");
    CHECK_EQ_STR(bad("GET /t -> sequence 1 2 3 4 5 6 7 8 9"), "too many sequence values (max 8)");
    CHECK_EQ_STR(bad("GET /t -> sequence 17 hot"), "bad sequence value (number, -55 to 125)");
    CHECK_EQ_STR(bad("GET /t -> sequence 126"), "bad sequence value (number, -55 to 125)");
    CHECK_EQ_STR(bad("GET /t -> sequence -56"), "bad sequence value (number, -55 to 125)");
    CHECK_EQ_STR(bad("GET /t -> sequence 1."), "bad sequence value (number, -55 to 125)");
    CHECK_EQ_STR(bad("GET /t -> sequence .5"), "bad sequence value (number, -55 to 125)");
    CHECK_EQ_STR(bad("GET /t -> sequence 1e2"), "bad sequence value (number, -55 to 125)");
    CHECK_EQ_STR(bad("GET /t -> sequence 17,18"), "bad sequence value (number, -55 to 125)");

    /* Each request takes the next value; after the last it starts over. */
    mt_rules_t t = {0};
    l = ok("GET /temperature.json -> sequence 17 18 19");
    CHECK(mt_rules_add(&t, &l.rule, NULL));
    float want[] = {17, 18, 19, 17, 18, 19, 17};
    for (int i = 0; i < 7; i++) {
        mt_rule_t got;
        CHECK(mt_rules_take(&t, MT_M_GET, "/temperature.json?x=1", &got));
        CHECK_EQ_INT(got.action, MT_ACT_SEQUENCE);
        CHECK(got.seq[got.seq_pos] == want[i]);
    }
    /* Other methods and paths don't move it. */
    mt_rule_t got;
    CHECK(!mt_rules_take(&t, MT_M_POST, "/temperature.json", &got));
    CHECK(!mt_rules_take(&t, MT_M_GET, "/info.json", &got));
    CHECK(mt_rules_take(&t, MT_M_GET, "/temperature.json", &got));
    CHECK(got.seq[got.seq_pos] == 18.0f);

    /* Setting the rule again starts from the first value. */
    CHECK(mt_rules_add(&t, &l.rule, NULL));
    CHECK_EQ_INT(t.n, 1);
    CHECK(mt_rules_take(&t, MT_M_GET, "/temperature.json", &got));
    CHECK(got.seq[got.seq_pos] == 17.0f);

    /* A respond rule taken the same way is unchanged. */
    l = ok("GET /a -> 503");
    CHECK(mt_rules_add(&t, &l.rule, NULL));
    CHECK(mt_rules_take(&t, MT_M_GET, "/a", &got));
    CHECK_EQ_INT(got.status, 503);
    CHECK_EQ_INT(got.action, MT_ACT_RESPOND);

    /* -> normal removes it. */
    CHECK(mt_rules_remove(&t, MT_M_GET, "/temperature.json"));
    CHECK(!mt_rules_take(&t, MT_M_GET, "/temperature.json", &got));
}

/* Server additions: DELETE, the server's paths, 507. */
static void test_server(void)
{
    mt_line_t l = ok("DELETE /devices/7c:df:a1:a4:8f:44 -> 500");
    CHECK_EQ_INT(l.rule.method, MT_M_DELETE);
    CHECK_EQ_STR(l.rule.path, "/devices/7c:df:a1:a4:8f:44");

    mt_rules_t t = {0};
    CHECK(mt_rules_add(&t, &l.rule, NULL));
    l = ok("GET /devices/7c:df:a1:a4:8f:44/history -> sequence 20 21");
    CHECK(mt_rules_add(&t, &l.rule, NULL));
    l = ok("POST /report -> 507 {\"error\":\"registry full\"}");
    CHECK(mt_rules_add(&t, &l.rule, NULL));
    l = ok("ANY /devices -> 503");
    CHECK(mt_rules_add(&t, &l.rule, NULL));

    CHECK(mt_rules_find(&t, MT_M_GET, "/devices/7c:df:a1:a4:8f:44") == NULL);
    CHECK_EQ_INT(mt_rules_find(&t, MT_M_DELETE, "/devices/7c:df:a1:a4:8f:44")->status, 500);
    CHECK_EQ_INT(mt_rules_find(&t, MT_M_DELETE, "/devices")->status, 503);
    CHECK_EQ_INT(mt_rules_find(&t, MT_M_POST, "/report")->status, 507);
    CHECK(mt_rules_find(&t, MT_M_GET, "/report") == NULL);
    CHECK(mt_rules_find(&t, MT_M_GET, "/devices/7c:df:a1:a4:8f:44/history?a=b") != NULL);

    char buf[40];
    CHECK_EQ_STR(mt_status_line(507, buf, sizeof(buf)), "507 Insufficient Storage");
}

/* docs/mt-control.md "MQTT": the broker directives. */
static void test_mqtt_parse(void)
{
    mt_line_t l = ok("mqtt off");
    CHECK_EQ_INT(l.kind, MT_LINE_MQTT);
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_ON);
    CHECK(!l.mqtt.on);
    l = ok("mqtt on");
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_ON);
    CHECK(l.mqtt.on);
    l = ok("mqtt publish off");
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_PUBLISH);
    CHECK(!l.mqtt.on);
    l = ok("mqtt publish on ");
    CHECK(l.mqtt.on);

    /* the TimeAppDemo test step, verbatim (spaces inside the JSON kept) */
    l = ok("mqtt payload mt/system/time {\"time\":\"10:22 PM\"}");
    CHECK_EQ_INT(l.kind, MT_LINE_MQTT);
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_PAYLOAD);
    CHECK_EQ_STR(l.mqtt.topic, "mt/system/time");
    CHECK_EQ_STR(l.mqtt.body, "{\"time\":\"10:22 PM\"}");
    l = ok("mqtt payload mt/system/time {\"time\":\"10:22PM\"}");
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_PAYLOAD);
    CHECK_EQ_STR(l.mqtt.topic, "mt/system/time");
    CHECK_EQ_STR(l.mqtt.body, "{\"time\":\"10:22PM\"}");
    /* the rest of the line, as-is (inner spaces kept, ends trimmed) */
    l = ok("mqtt payload mt/system/info   not { json  at all  ");
    CHECK_EQ_STR(l.mqtt.body, "not { json  at all");
    l = ok("mqtt payload mt/device/7c:df:a1:a4:8f:44 {\"mac\":\"{mac}\",\"ts\":{ts_ms}}");
    CHECK_EQ_STR(l.mqtt.topic, "mt/device/7c:df:a1:a4:8f:44");
    CHECK_EQ_STR(l.mqtt.body, "{\"mac\":\"{mac}\",\"ts\":{ts_ms}}");
    l = ok("mqtt payload mt/system/time empty");
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_PAYLOAD);
    CHECK_EQ_STR(l.mqtt.body, "");
    l = ok("mqtt payload mt/system/time normal");
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_PAYLOAD_NORMAL);
    CHECK_EQ_STR(l.mqtt.topic, "mt/system/time");
    /* "empty"/"normal" only as the whole body */
    l = ok("mqtt payload mt/system/time empty please");
    CHECK_EQ_STR(l.mqtt.body, "empty please");

    l = ok("mqtt sequence 20 21.5 -3");
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_SEQUENCE);
    CHECK_EQ_INT(l.mqtt.seq_n, 3);
    CHECK(l.mqtt.seq[1] == 21.5f);
    CHECK(l.mqtt.seq[2] == -3.0f);
    l = ok("mqtt sequence normal");
    CHECK_EQ_INT(l.mqtt.op, MT_MQTT_SEQUENCE_NORMAL);

    CHECK_EQ_STR(bad("mqtt"), "expected mqtt on|off, publish, payload or sequence");
    /* messages as fake_hub.py's _mqtt_directive */
    CHECK_EQ_STR(bad("mqtt maybe"),
                 "unknown mqtt directive 'maybe' (on, off, publish, payload or sequence)");
    CHECK_EQ_STR(bad("mqtt off now"),
                 "unknown mqtt directive 'off' (on, off, publish, payload or sequence)");
    CHECK_EQ_STR(bad("mqtt publish"), "expected mqtt publish on|off");
    CHECK_EQ_STR(bad("mqtt publish maybe"), "expected mqtt publish on|off");
    CHECK_EQ_STR(bad("mqtt publish on now"), "expected mqtt publish on|off");
    CHECK_EQ_STR(bad("mqtt payload"), "expected mqtt payload <topic> <body>|empty|normal");
    CHECK_EQ_STR(bad("mqtt payload mt/system/time"),
                 "expected mqtt payload <topic> <body>|empty|normal");
    CHECK_EQ_STR(bad("mqtt payload mt/system/time   "),
                 "expected mqtt payload <topic> <body>|empty|normal");
#define BAD_TOPIC(t) "bad topic '" t "': write the whole topic, mt/system/time, " \
                     "mt/system/info or mt/device/<mac> (mac lower case with colons)"
    CHECK_EQ_STR(bad("mqtt payload system/time {}"), BAD_TOPIC("system/time")); /* no mt/ */
    CHECK_EQ_STR(bad("mqtt payload ts/system/time {}"), BAD_TOPIC("ts/system/time"));
    CHECK_EQ_STR(bad("mqtt payload mt/system/other {}"), BAD_TOPIC("mt/system/other"));
    CHECK_EQ_STR(bad("mqtt payload mt/device/7C:DF:A1:A4:8F:44 {}"),
                 BAD_TOPIC("mt/device/7C:DF:A1:A4:8F:44")); /* upper case */
    CHECK_EQ_STR(bad("mqtt payload mt/device/7cdfa1a48f44 {}"),
                 BAD_TOPIC("mt/device/7cdfa1a48f44"));
    CHECK_EQ_STR(bad("mqtt payload mt/device/7c:df:a1:a4:8f:44/x {}"),
                 BAD_TOPIC("mt/device/7c:df:a1:a4:8f:44/x"));
    CHECK_EQ_STR(bad("mqtt payload mt/# {}"), BAD_TOPIC("mt/#"));
    /* a bad topic without a body: the missing body is reported first */
    CHECK_EQ_STR(bad("mqtt payload nope"), "expected mqtt payload <topic> <body>|empty|normal");
#undef BAD_TOPIC
    char line[300];
    snprintf(line, sizeof(line), "mqtt payload mt/device/%064d {}", 0);
    CHECK_EQ_STR(bad(line), "topic too long (max 63)");
    char body[202];
    memset(body, 'x', 201);
    body[201] = '\0';
    snprintf(line, sizeof(line), "mqtt payload mt/system/info %s", body);
    CHECK_EQ_STR(bad(line), "payload too long (max 200 bytes)");
    body[200] = '\0';
    snprintf(line, sizeof(line), "mqtt payload mt/system/info %s", body);
    l = ok(line);
    CHECK_EQ_INT(strlen(l.mqtt.body), 200);

    CHECK_EQ_STR(bad("mqtt sequence"), "missing sequence values");
    CHECK_EQ_STR(bad("mqtt sequence 1 2 3 4 5 6 7 8 9"), "too many sequence values (max 8)");
    CHECK_EQ_STR(bad("mqtt sequence 126"), "bad sequence value (number, -55 to 125)");
    CHECK_EQ_STR(bad("mqtt sequence 20 abc"), "bad sequence value (number, -55 to 125)");
    CHECK_EQ_STR(bad("mqtt sequence normal 20"), "bad sequence value (number, -55 to 125)");

    CHECK(mt_mqtt_topic_valid("mt/system/time"));
    CHECK(mt_mqtt_topic_valid("mt/system/info"));
    CHECK(mt_mqtt_topic_valid("mt/device/00:11:22:aa:bb:ff"));
    CHECK(!mt_mqtt_topic_valid("mt/device/00:11:22:aa:bb:fg"));
    CHECK(!mt_mqtt_topic_valid("mt/device/"));
    CHECK(!mt_mqtt_topic_valid(""));
}

/* MQTT overrides share the 16-rule budget with HTTP rules. */
static void test_mqtt_table(void)
{
    static mt_rules_t t;
    const char *err = NULL;
    mt_rules_clear(&t);
    CHECK_EQ_INT(mt_rules_count(&t), 0);

    CHECK(mt_mqtt_payload_set(&t, "mt/system/time", "{\"time\":\"10:22PM\"}", &err));
    CHECK(mt_mqtt_payload_set(&t, "mt/system/info", "", &err));
    CHECK_EQ_INT(mt_rules_count(&t), 2);
    /* same topic replaces */
    CHECK(mt_mqtt_payload_set(&t, "mt/system/time", "", &err));
    CHECK_EQ_INT(mt_rules_count(&t), 2);
    CHECK_EQ_STR(mt_mqtt_payload_find(&t, "mt/system/time")->body, "");
    CHECK(mt_mqtt_payload_find(&t, "mt/device/00:11:22:33:44:55") == NULL);

    float v[3] = { 20.0f, 21.0f, 22.0f };
    float got;
    CHECK(!mt_mqtt_sequence_next(&t, &got));
    CHECK(mt_mqtt_sequence_set(&t, v, 3, &err));
    CHECK_EQ_INT(mt_rules_count(&t), 3);
    CHECK(mt_mqtt_sequence_next(&t, &got) && got == 20.0f);
    CHECK(mt_mqtt_sequence_next(&t, &got) && got == 21.0f);
    CHECK(mt_mqtt_sequence_next(&t, &got) && got == 22.0f);
    CHECK(mt_mqtt_sequence_next(&t, &got) && got == 20.0f); /* wraps */
    /* setting it again starts at t1 and does not count twice */
    CHECK(mt_mqtt_sequence_set(&t, v + 1, 2, &err));
    CHECK_EQ_INT(mt_rules_count(&t), 3);
    CHECK(mt_mqtt_sequence_next(&t, &got) && got == 21.0f);

    /* fill the budget with HTTP rules: 3 MQTT + 13 HTTP = 16 */
    char line[64];
    for (int i = 0; i < 13; i++) {
        snprintf(line, sizeof(line), "GET /r%d -> 200", i);
        mt_rule_t r = rule(line);
        CHECK(mt_rules_add(&t, &r, &err));
    }
    CHECK_EQ_INT(mt_rules_count(&t), MT_RULES_MAX);
    mt_rule_t r = rule("GET /one-too-many -> 200");
    err = NULL;
    CHECK(!mt_rules_add(&t, &r, &err));
    CHECK_EQ_STR(err, "too many rules (max 16)");
    err = NULL;
    CHECK(!mt_mqtt_payload_set(&t, "mt/device/00:11:22:33:44:55", "{}", &err));
    CHECK_EQ_STR(err, "too many rules (max 16)");
    /* replacing still works when full */
    CHECK(mt_mqtt_payload_set(&t, "mt/system/info", "x", &err));
    CHECK(mt_mqtt_sequence_set(&t, v, 1, &err));

    /* removing frees budget */
    CHECK(mt_mqtt_sequence_clear(&t));
    CHECK(!mt_mqtt_sequence_clear(&t));
    CHECK_EQ_INT(mt_rules_count(&t), 15);
    CHECK(mt_mqtt_payload_set(&t, "mt/device/00:11:22:33:44:55", "{}", &err));
    err = NULL;
    CHECK(!mt_mqtt_sequence_set(&t, v, 1, &err));
    CHECK_EQ_STR(err, "too many rules (max 16)");
    CHECK(mt_mqtt_payload_remove(&t, "mt/system/time"));
    CHECK(!mt_mqtt_payload_remove(&t, "mt/system/time"));
    CHECK(mt_mqtt_payload_find(&t, "mt/system/info") != NULL);
    CHECK(mt_mqtt_payload_find(&t, "mt/device/00:11:22:33:44:55") != NULL);
    CHECK_EQ_INT(mt_rules_count(&t), 15);

    mt_rules_clear(&t);
    CHECK_EQ_INT(mt_rules_count(&t), 0);
    CHECK(mt_mqtt_payload_find(&t, "mt/system/info") == NULL);
    CHECK(!mt_mqtt_sequence_next(&t, &got));
}

int main(void)
{
    test_server();
    test_respond();
    test_hang_delay();
    test_directives();
    test_errors();
    test_table();
    test_expand();
    test_content_type_status();
    test_normal_removes();
    test_sequence();
    test_mqtt_parse();
    test_mqtt_table();

    printf("%s: %d checks, %d failures\n",
           s_failures ? "FAILED" : "OK", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
