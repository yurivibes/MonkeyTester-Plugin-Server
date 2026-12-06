/*
 * test_mqtt_broker.c — runs the real broker (main/mqtt_broker.c +
 * mqtt_codec.c) on the host, with FreeRTOS / lwIP / esp_log replaced by the
 * thin POSIX shims in test/host/shim/, and drives it over loopback TCP as
 * raw MQTT 3.1.1 clients: CONNECT/CONNACK, the client cap, retained
 * messages and their clearing, `+` / `#` filters, live delivery, PINGREQ,
 * QoS 1/2 acknowledgements for (dropped) client publishes, UNSUBSCRIBE,
 * `mqtt off` / on, drop on Wi-Fi off, the 4 KiB packet cap, keep-alive,
 * and the `mqtt payload` directives end to end: rule line -> mt_rules
 * table -> mt_mqtt_select (what mqtt_feed.c publishes) -> broker ->
 * subscriber (override, empty, normal, publish off; the TimeAppDemo step).
 *
 *   test/host/run.sh
 */

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "mqtt_broker.h"
#include "mqtt_codec.h"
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

static uint16_t s_port;

/* ─────────────────────────── client helpers ─────────────────────────── */

typedef struct {
    uint8_t type, flags;
    uint8_t body[8192];
    size_t  len;
} pkt_t;

static int tcp_connect(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(s_port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void send_all(int fd, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n > 0) {
        ssize_t k = send(fd, b, n, MSG_NOSIGNAL);
        if (k <= 0) {
            return;
        }
        b += k;
        n -= (size_t)k;
    }
}

/* 1 = byte read, 0 = closed, -1 = timeout / error */
static int read_exact(int fd, uint8_t *p, size_t n, int timeout_ms)
{
    while (n > 0) {
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        if (poll(&pf, 1, timeout_ms) <= 0) {
            return -1;
        }
        ssize_t k = recv(fd, p, n, 0);
        if (k == 0) {
            return 0;
        }
        if (k < 0) {
            return errno == ECONNRESET ? 0 : -1;
        }
        p += k;
        n -= (size_t)k;
    }
    return 1;
}

/* 1 = packet, 0 = closed, -1 = nothing within timeout */
static int read_pkt(int fd, pkt_t *pk, int timeout_ms)
{
    uint8_t h;
    int r = read_exact(fd, &h, 1, timeout_ms);
    if (r <= 0) {
        return r;
    }
    size_t len = 0, mult = 1;
    for (int i = 0; i < 4; i++) {
        uint8_t b;
        if (read_exact(fd, &b, 1, 1000) <= 0) {
            return 0;
        }
        len += (b & 0x7F) * mult;
        mult *= 128;
        if (!(b & 0x80)) {
            break;
        }
    }
    pk->type = h >> 4;
    pk->flags = h & 0x0F;
    pk->len = len;
    if (len > sizeof(pk->body)) {
        return 0;
    }
    return len ? (read_exact(fd, pk->body, len, 1000) == 1 ? 1 : 0) : 1;
}

/* Is the connection closed by the server (within timeout)? */
static bool closed_by_server(int fd, int timeout_ms)
{
    pkt_t pk;
    for (;;) {
        int r = read_pkt(fd, &pk, timeout_ms);
        if (r == 0) {
            return true;
        }
        if (r < 0) {
            return false;
        }
        /* skip anything still queued */
    }
}

static void send_connect(int fd, const char *id, uint16_t keepalive, uint8_t level)
{
    uint8_t body[64] = { 0, 4, 'M', 'Q', 'T', 'T', level, 0x02,
                         (uint8_t)(keepalive >> 8), (uint8_t)keepalive };
    size_t n = 10, il = strlen(id);
    body[n++] = 0;
    body[n++] = (uint8_t)il;
    memcpy(body + n, id, il);
    n += il;
    uint8_t out[80];
    send_all(fd, out, mqtt_build(out, sizeof(out), MQTT_CONNECT, 0, body, n));
}

/* CONNACK return code, or -1 if none / closed. */
static int connect_client(int *fdp, const char *id, uint16_t keepalive)
{
    int fd = tcp_connect();
    *fdp = fd;
    if (fd < 0) {
        return -1;
    }
    send_connect(fd, id, keepalive, 4);
    pkt_t pk;
    if (read_pkt(fd, &pk, 2000) != 1 || pk.type != MQTT_CONNACK || pk.len != 2) {
        return -1;
    }
    return pk.body[1];
}

/* SUBSCRIBE (or UNSUBSCRIBE) with n filters; returns the ack packet. */
static int subscribe(int fd, bool unsub, uint16_t pid, const char **filters, int n, pkt_t *ack)
{
    uint8_t body[512];
    size_t k = 0;
    body[k++] = (uint8_t)(pid >> 8);
    body[k++] = (uint8_t)pid;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(filters[i]);
        body[k++] = (uint8_t)(l >> 8);
        body[k++] = (uint8_t)l;
        memcpy(body + k, filters[i], l);
        k += l;
        if (!unsub) {
            body[k++] = 1; /* asks QoS 1, gets 0 */
        }
    }
    uint8_t out[600];
    send_all(fd, out, mqtt_build(out, sizeof(out), unsub ? MQTT_UNSUBSCRIBE : MQTT_SUBSCRIBE,
                                 2, body, k));
    return read_pkt(fd, ack, 2000);
}

/* A received PUBLISH: topic and payload. */
static bool pub_is(const pkt_t *pk, const char *topic, const char *payload, int retain)
{
    if (pk->type != MQTT_PUBLISH || pk->len < 2) {
        return false;
    }
    size_t tl = ((size_t)pk->body[0] << 8) | pk->body[1];
    size_t pl = pk->len - 2 - tl;
    return (pk->flags & 1) == retain && tl == strlen(topic) &&
           memcmp(pk->body + 2, topic, tl) == 0 && pl == strlen(payload) &&
           memcmp(pk->body + 2 + tl, payload, pl) == 0;
}

static int wait_clients(int want)
{
    for (int i = 0; i < 100; i++) {
        if (mqtt_broker_client_count() == want) {
            return want;
        }
        usleep(20000);
    }
    return mqtt_broker_client_count();
}

/* ─────────────────────────── tests ─────────────────────────── */

static void test_retained_and_filters(void)
{
    mqtt_broker_publish("mt/system/info", "{\"proto\":1}", 11);
    mqtt_broker_publish("mt/device/aa:aa:aa:aa:aa:aa", "A", 1);
    mqtt_broker_publish("mt/device/bb:bb:bb:bb:bb:bb", "B", 1);
    mqtt_broker_publish("mt/device/bb:bb:bb:bb:bb:bb", "", 0); /* cleared */

    int c1;
    CHECK_EQ_INT(connect_client(&c1, "c1", 30), MQTT_CONNACK_ACCEPTED);
    CHECK_EQ_INT(wait_clients(1), 1);

    const char *f1[] = { "mt/device/+", "bad/#/x" };
    pkt_t pk;
    CHECK_EQ_INT(subscribe(c1, false, 0x1234, f1, 2, &pk), 1);
    CHECK_EQ_INT(pk.type, MQTT_SUBACK);
    CHECK_EQ_INT(pk.len, 4);
    CHECK(pk.body[0] == 0x12 && pk.body[1] == 0x34);
    CHECK_EQ_INT(pk.body[2], 0);                    /* granted QoS 0 */
    CHECK_EQ_INT(pk.body[3], MQTT_SUBACK_FAILURE);  /* invalid filter */
    /* retained: only aa (bb was cleared), retain flag set */
    CHECK_EQ_INT(read_pkt(c1, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/device/aa:aa:aa:aa:aa:aa", "A", 1));
    CHECK_EQ_INT(read_pkt(c1, &pk, 200), -1);

    /* live: matching topics only, retain flag clear; empty = cleared */
    mqtt_broker_publish("mt/system/time", "{\"time\":\"10:22PM\"}", 18);
    mqtt_broker_publish("mt/device/cc:cc:cc:cc:cc:cc", "C", 1);
    CHECK_EQ_INT(read_pkt(c1, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/device/cc:cc:cc:cc:cc:cc", "C", 0));
    mqtt_broker_publish("mt/device/aa:aa:aa:aa:aa:aa", "", 0);
    CHECK_EQ_INT(read_pkt(c1, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/device/aa:aa:aa:aa:aa:aa", "", 0));
    CHECK_EQ_INT(read_pkt(c1, &pk, 200), -1);

    /* PINGREQ */
    uint8_t ping[2] = { 0xC0, 0 };
    send_all(c1, ping, 2);
    CHECK_EQ_INT(read_pkt(c1, &pk, 1000), 1);
    CHECK_EQ_INT(pk.type, MQTT_PINGRESP);

    /* client publishes: acknowledged, never delivered */
    uint8_t out[64];
    const uint8_t q0[] = { 0, 27, 'm', 't', '/', 'd', 'e', 'v', 'i', 'c', 'e', '/',
                           'z', 'z', ':', 'z', 'z', ':', 'z', 'z', ':', 'z', 'z', ':', 'z', 'z', ':',
                           'z', 'z', 'x' };
    send_all(c1, out, mqtt_build(out, sizeof(out), MQTT_PUBLISH, 0, q0, sizeof(q0)));
    const uint8_t q1[] = { 0, 1, 't', 0, 7, 'x' };
    send_all(c1, out, mqtt_build(out, sizeof(out), MQTT_PUBLISH, 0x02, q1, sizeof(q1)));
    CHECK_EQ_INT(read_pkt(c1, &pk, 1000), 1);
    CHECK(pk.type == MQTT_PUBACK && pk.len == 2 && pk.body[1] == 7);
    const uint8_t q2[] = { 0, 1, 't', 0, 8, 'x' };
    send_all(c1, out, mqtt_build(out, sizeof(out), MQTT_PUBLISH, 0x04, q2, sizeof(q2)));
    CHECK_EQ_INT(read_pkt(c1, &pk, 1000), 1);
    CHECK(pk.type == MQTT_PUBREC && pk.len == 2 && pk.body[1] == 8);
    const uint8_t rel[] = { 0, 8 };
    send_all(c1, out, mqtt_build(out, sizeof(out), MQTT_PUBREL, 0x02, rel, 2));
    CHECK_EQ_INT(read_pkt(c1, &pk, 1000), 1);
    CHECK(pk.type == MQTT_PUBCOMP && pk.len == 2 && pk.body[1] == 8);
    CHECK_EQ_INT(read_pkt(c1, &pk, 200), -1); /* the QoS 0 publish was dropped */

    /* UNSUBSCRIBE */
    const char *f2[] = { "mt/device/+" };
    CHECK_EQ_INT(subscribe(c1, true, 0x0102, f2, 1, &pk), 1);
    CHECK(pk.type == MQTT_UNSUBACK && pk.len == 2 && pk.body[1] == 0x02);
    mqtt_broker_publish("mt/device/cc:cc:cc:cc:cc:cc", "C2", 2);
    CHECK_EQ_INT(read_pkt(c1, &pk, 200), -1);

    /* mt/#: the whole retained state (info, time, cc) */
    const char *f3[] = { "mt/#" };
    CHECK_EQ_INT(subscribe(c1, false, 9, f3, 1, &pk), 1);
    CHECK_EQ_INT(pk.type, MQTT_SUBACK);
    int got = 0, info = 0, time_ = 0, cc = 0;
    while (read_pkt(c1, &pk, 300) == 1) {
        got++;
        info += pub_is(&pk, "mt/system/info", "{\"proto\":1}", 1);
        time_ += pub_is(&pk, "mt/system/time", "{\"time\":\"10:22PM\"}", 1);
        cc += pub_is(&pk, "mt/device/cc:cc:cc:cc:cc:cc", "C2", 1);
    }
    CHECK_EQ_INT(got, 3);
    CHECK(info == 1 && time_ == 1 && cc == 1);

    char topics[MQTT_BROKER_RETAINED_MAX][MQTT_BROKER_TOPIC_MAX];
    CHECK_EQ_INT(mqtt_broker_retained_topics(topics, MQTT_BROKER_RETAINED_MAX), 3);

    /* DISCONNECT */
    uint8_t disc[2] = { 0xE0, 0 };
    send_all(c1, disc, 2);
    CHECK(closed_by_server(c1, 2000));
    close(c1);
    CHECK_EQ_INT(wait_clients(0), 0);
}

static void test_cap_and_off(void)
{
    int c[5];
    for (int i = 0; i < 4; i++) {
        char id[8];
        snprintf(id, sizeof(id), "cap%d", i);
        CHECK_EQ_INT(connect_client(&c[i], id, 60), MQTT_CONNACK_ACCEPTED);
    }
    CHECK_EQ_INT(wait_clients(4), 4);
    /* the 5th: CONNACK 3, then closed */
    CHECK_EQ_INT(connect_client(&c[4], "cap4", 60), MQTT_CONNACK_UNAVAILABLE);
    CHECK(closed_by_server(c[4], 2000));
    close(c[4]);
    CHECK_EQ_INT(mqtt_broker_client_count(), 4);

    /* `mqtt off`: every client dropped (no DISCONNECT), new ones refused */
    mqtt_broker_set_accepting(false);
    for (int i = 0; i < 4; i++) {
        CHECK(closed_by_server(c[i], 2000));
        close(c[i]);
    }
    CHECK_EQ_INT(wait_clients(0), 0);
    int r;
    CHECK_EQ_INT(connect_client(&r, "off", 60), MQTT_CONNACK_UNAVAILABLE);
    CHECK(closed_by_server(r, 2000));
    close(r);

    /* `mqtt on`: accepted again, retained state as normal */
    mqtt_broker_set_accepting(true);
    CHECK_EQ_INT(connect_client(&r, "on", 60), MQTT_CONNACK_ACCEPTED);
    const char *f[] = { "mt/system/info" };
    pkt_t pk;
    CHECK_EQ_INT(subscribe(r, false, 1, f, 1, &pk), 1);
    CHECK_EQ_INT(read_pkt(r, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/system/info", "{\"proto\":1}", 1));

    /* Wi-Fi off: connections dropped, but new ones accepted */
    mqtt_broker_drop_clients();
    CHECK(closed_by_server(r, 2000));
    close(r);
    CHECK_EQ_INT(connect_client(&r, "again", 60), MQTT_CONNACK_ACCEPTED);
    close(r);
    CHECK_EQ_INT(wait_clients(0), 0);
}

static void test_protocol_errors(void)
{
    /* MQTT 3.1 (level 3): CONNACK 1 and close */
    int fd = tcp_connect();
    send_connect(fd, "old", 60, 3);
    pkt_t pk;
    CHECK_EQ_INT(read_pkt(fd, &pk, 2000), 1);
    CHECK(pk.type == MQTT_CONNACK && pk.body[1] == MQTT_CONNACK_BAD_PROTOCOL);
    CHECK(closed_by_server(fd, 2000));
    close(fd);

    /* first packet not CONNECT */
    fd = tcp_connect();
    uint8_t ping[2] = { 0xC0, 0 };
    send_all(fd, ping, 2);
    CHECK(closed_by_server(fd, 2000));
    close(fd);

    /* packet cap: 4097 bytes is refused as soon as the header is in */
    CHECK_EQ_INT(connect_client(&fd, "big", 60), MQTT_CONNACK_ACCEPTED);
    uint8_t hdr[3] = { 0x30, 0x81, 0x20 };
    send_all(fd, hdr, 3);
    CHECK(closed_by_server(fd, 2000));
    close(fd);

    /* 4096 is fine (dropped publish), connection stays */
    CHECK_EQ_INT(connect_client(&fd, "max", 60), MQTT_CONNACK_ACCEPTED);
    static uint8_t big[3 + 4096] = { 0x30, 0x80, 0x20, 0, 1, 't' };
    send_all(fd, big, sizeof(big));
    send_all(fd, ping, 2);
    CHECK_EQ_INT(read_pkt(fd, &pk, 2000), 1);
    CHECK_EQ_INT(pk.type, MQTT_PINGRESP);
    close(fd);

    /* keep-alive 1 s: closed after 1.5 s without a packet */
    CHECK_EQ_INT(connect_client(&fd, "ka", 1), MQTT_CONNACK_ACCEPTED);
    CHECK(!closed_by_server(fd, 1000));
    CHECK(closed_by_server(fd, 3000));
    close(fd);
    CHECK_EQ_INT(wait_clients(0), 0);
}

/* ─────────────── directives end to end (mqtt_feed.c's out()) ─────────────── */

static mt_rules_t s_table;
static bool       s_publish_on = true;
static const mt_vars_t s_vars = { "tsserver-1a2b3c", "aa:bb:cc:1a:2b:3c", "192.168.130.20", 42 };

/* A `rule` line as mt_control.c applies it (payload / normal / publish). */
static bool apply(const char *line)
{
    mt_line_t l;
    const char *err = NULL;
    if (!mt_rule_parse(line, &l, &err) || l.kind != MT_LINE_MQTT) {
        printf("rule rejected: %s: %s\n", line, err ? err : "?");
        return false;
    }
    switch (l.mqtt.op) {
    case MT_MQTT_PAYLOAD:
        return mt_mqtt_payload_set(&s_table, l.mqtt.topic, l.mqtt.body, &err);
    case MT_MQTT_PAYLOAD_NORMAL:
        mt_mqtt_payload_remove(&s_table, l.mqtt.topic);
        return true;
    case MT_MQTT_PUBLISH:
        s_publish_on = l.mqtt.on;
        return true;
    default:
        return true;
    }
}

/* The feed publishing topic with its real payload ("" = none). */
static void feed_out(const char *topic, const char *real)
{
    const mt_mqtt_payload_t *o = mt_mqtt_payload_find(&s_table, topic);
    char buf[512];
    const char *p;
    size_t n;
    if (mt_mqtt_select(s_publish_on, o ? o->body : NULL, real, strlen(real), &s_vars,
                       buf, sizeof(buf), &p, &n)) {
        mqtt_broker_publish(topic, p, n);
    }
}

static void test_directives(void)
{
    mt_rules_clear(&s_table);
    /* unsynced clock: no real time payload, the retained topic is empty */
    feed_out("mt/system/time", "");

    int fd;
    CHECK_EQ_INT(connect_client(&fd, "TimeAppDemo", 60), MQTT_CONNACK_ACCEPTED);
    const char *f[] = { "mt/system/time" };
    pkt_t pk;
    CHECK_EQ_INT(subscribe(fd, false, 1, f, 1, &pk), 1);
    CHECK_EQ_INT(pk.type, MQTT_SUBACK);
    CHECK_EQ_INT(read_pkt(fd, &pk, 200), -1); /* nothing retained yet */

    /* the run-357 step: override while time_synced is false */
    CHECK(apply("mqtt payload mt/system/time {\"time\":\"10:22 PM\"}"));
    feed_out("mt/system/time", "");
    CHECK_EQ_INT(read_pkt(fd, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/system/time", "{\"time\":\"10:22 PM\"}", 0));
    /* the next tick (real time now synced) still sends the override */
    feed_out("mt/system/time", "{\"time\":\"3:04PM\"}");
    CHECK_EQ_INT(read_pkt(fd, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/system/time", "{\"time\":\"10:22 PM\"}", 0));

    /* a late subscriber gets it retained */
    int fd2;
    CHECK_EQ_INT(connect_client(&fd2, "late", 60), MQTT_CONNACK_ACCEPTED);
    CHECK_EQ_INT(subscribe(fd2, false, 2, f, 1, &pk), 1);
    CHECK_EQ_INT(read_pkt(fd2, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/system/time", "{\"time\":\"10:22 PM\"}", 1));
    close(fd2);

    /* placeholders are filled */
    CHECK(apply("mqtt payload mt/system/time {\"ip\":\"{ip}\",\"ts\":{ts_ms}}"));
    feed_out("mt/system/time", "");
    CHECK_EQ_INT(read_pkt(fd, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/system/time", "{\"ip\":\"192.168.130.20\",\"ts\":42}", 0));

    /* empty: a zero-byte payload, which clears the retained message */
    CHECK(apply("mqtt payload mt/system/time empty"));
    feed_out("mt/system/time", "{\"time\":\"3:04PM\"}");
    CHECK_EQ_INT(read_pkt(fd, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/system/time", "", 0));
    char topics[MQTT_BROKER_RETAINED_MAX][MQTT_BROKER_TOPIC_MAX];
    int nret = mqtt_broker_retained_topics(topics, MQTT_BROKER_RETAINED_MAX);
    for (int i = 0; i < nret; i++) {
        CHECK(strcmp(topics[i], "mt/system/time") != 0);
    }

    /* publish off: nothing goes out; on again: the real payload */
    CHECK(apply("mqtt payload mt/system/time normal"));
    CHECK(apply("mqtt publish off"));
    feed_out("mt/system/time", "{\"time\":\"3:04PM\"}");
    CHECK_EQ_INT(read_pkt(fd, &pk, 200), -1);
    CHECK(apply("mqtt publish on"));
    /* normal: the real payload again */
    feed_out("mt/system/time", "{\"time\":\"3:05PM\"}");
    CHECK_EQ_INT(read_pkt(fd, &pk, 1000), 1);
    CHECK(pub_is(&pk, "mt/system/time", "{\"time\":\"3:05PM\"}", 0));

    close(fd);
    CHECK_EQ_INT(wait_clients(0), 0);
}

int main(void)
{
    s_port = (uint16_t)(20000 + getpid() % 20000);
    if (mqtt_broker_start(s_port, 4) != ESP_OK) {
        printf("FAILED: broker did not start on port %u\n", s_port);
        return 1;
    }
    CHECK_EQ_INT(mqtt_broker_port(), s_port);
    test_retained_and_filters();
    test_cap_and_off();
    test_protocol_errors();
    test_directives();

    printf("%s: %d checks, %d failures (broker on 127.0.0.1:%u)\n",
           s_failures ? "FAILED" : "OK", s_checks, s_failures, s_port);
    return s_failures ? 1 : 0;
}
