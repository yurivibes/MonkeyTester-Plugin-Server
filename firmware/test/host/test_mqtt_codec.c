/*
 * test_mqtt_codec.c — host unit tests for the broker's MQTT 3.1.1 wire
 * format (main/mqtt_codec.c): framing + packet cap, CONNECT / SUBSCRIBE /
 * PUBLISH parsing, builders, topic filters. Expected behaviour mirrors
 * MonkeyTester-Esp32-Server/fake_mqtt.py.
 *
 *   test/host/run.sh
 */

#include <stdio.h>
#include <string.h>

#include "mqtt_codec.h"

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

static void test_length(void)
{
    uint8_t b[4];
    CHECK_EQ_INT(mqtt_encode_len(0, b), 1);
    CHECK_EQ_INT(b[0], 0);
    CHECK_EQ_INT(mqtt_encode_len(127, b), 1);
    CHECK_EQ_INT(mqtt_encode_len(128, b), 2);
    CHECK(b[0] == 0x80 && b[1] == 0x01);
    CHECK_EQ_INT(mqtt_encode_len(16383, b), 2);
    CHECK(b[0] == 0xFF && b[1] == 0x7F);
    CHECK_EQ_INT(mqtt_encode_len(16384, b), 3);
    CHECK_EQ_INT(mqtt_encode_len(268435455, b), 4);
    CHECK_EQ_INT(mqtt_encode_len(268435456, b), 0);
}

static void test_frame(void)
{
    uint8_t type, flags;
    size_t hl, bl;
    const uint8_t ping[] = { 0xC0, 0x00 };
    CHECK_EQ_INT(mqtt_frame(ping, 1, &type, &flags, &hl, &bl), MQTT_FRAME_NEED_MORE);
    CHECK_EQ_INT(mqtt_frame(ping, 2, &type, &flags, &hl, &bl), MQTT_FRAME_OK);
    CHECK_EQ_INT(type, MQTT_PINGREQ);
    CHECK_EQ_INT(hl, 2);
    CHECK_EQ_INT(bl, 0);

    /* 200-byte body, two length bytes: needs all 203 bytes */
    uint8_t big[300] = { 0x30, 0xC8, 0x01 };
    CHECK_EQ_INT(mqtt_frame(big, 2, &type, &flags, &hl, &bl), MQTT_FRAME_NEED_MORE);
    CHECK_EQ_INT(mqtt_frame(big, 202, &type, &flags, &hl, &bl), MQTT_FRAME_NEED_MORE);
    CHECK_EQ_INT(mqtt_frame(big, 203, &type, &flags, &hl, &bl), MQTT_FRAME_OK);
    CHECK_EQ_INT(hl, 3);
    CHECK_EQ_INT(bl, 200);
    CHECK_EQ_INT(type, MQTT_PUBLISH);

    /* packet cap: 4096 ok, 4097 refused as soon as the length is known */
    uint8_t cap_ok[] = { 0x30, 0x80, 0x20 };   /* 4096 */
    uint8_t cap_bad[] = { 0x30, 0x81, 0x20 };  /* 4097 */
    CHECK_EQ_INT(mqtt_frame(cap_ok, 3, &type, &flags, &hl, &bl), MQTT_FRAME_NEED_MORE);
    CHECK_EQ_INT(mqtt_frame(cap_bad, 3, &type, &flags, &hl, &bl), MQTT_FRAME_TOO_LARGE);
    uint8_t five[] = { 0x30, 0xFF, 0xFF, 0xFF, 0xFF, 0x01 };
    CHECK_EQ_INT(mqtt_frame(five, 6, &type, &flags, &hl, &bl), MQTT_FRAME_BAD_LENGTH);
    /* flags kept */
    uint8_t sub[] = { 0x82, 0x00 };
    CHECK_EQ_INT(mqtt_frame(sub, 2, &type, &flags, &hl, &bl), MQTT_FRAME_OK);
    CHECK_EQ_INT(type, MQTT_SUBSCRIBE);
    CHECK_EQ_INT(flags, 2);
}

static void test_connect(void)
{
    /* "MQTT" level 4, clean session, keepalive 30, id "TimeAppDemo" */
    const uint8_t c[] = { 0, 4, 'M', 'Q', 'T', 'T', 4, 0x02, 0, 30,
                          0, 11, 'T', 'i', 'm', 'e', 'A', 'p', 'p', 'D', 'e', 'm', 'o' };
    mqtt_connect_t m;
    CHECK(mqtt_parse_connect(c, sizeof(c), &m));
    CHECK(m.proto_ok);
    CHECK_EQ_INT(m.keepalive, 30);
    CHECK_EQ_STR(m.client_id, "TimeAppDemo");

    /* MQTT 3.1 ("MQIsdp" level 3): CONNACK 1 */
    const uint8_t old[] = { 0, 6, 'M', 'Q', 'I', 's', 'd', 'p', 3, 0x02, 0, 60, 0, 1, 'x' };
    CHECK(mqtt_parse_connect(old, sizeof(old), &m));
    CHECK(!m.proto_ok);
    /* MQTT 5 */
    uint8_t v5[sizeof(c)];
    memcpy(v5, c, sizeof(c));
    v5[6] = 5;
    CHECK(mqtt_parse_connect(v5, sizeof(v5), &m));
    CHECK(!m.proto_ok);

    /* empty id, keepalive 0 */
    const uint8_t e[] = { 0, 4, 'M', 'Q', 'T', 'T', 4, 0x02, 0, 0, 0, 0 };
    CHECK(mqtt_parse_connect(e, sizeof(e), &m));
    CHECK(m.proto_ok);
    CHECK_EQ_INT(m.keepalive, 0);
    CHECK_EQ_STR(m.client_id, "");

    /* truncated */
    CHECK(!mqtt_parse_connect(c, 9, &m));
    CHECK(!mqtt_parse_connect(c, 14, &m));
    CHECK(!mqtt_parse_connect(c, 1, &m));

    /* long id: kept cut */
    uint8_t lid[12 + 40] = { 0, 4, 'M', 'Q', 'T', 'T', 4, 0x02, 0, 10, 0, 40 };
    memset(lid + 12, 'a', 40);
    CHECK(mqtt_parse_connect(lid, sizeof(lid), &m));
    CHECK_EQ_INT(strlen(m.client_id), MQTT_CLIENT_ID_MAX - 1);
}

static void test_strings(void)
{
    CHECK(mqtt_utf8_valid((const uint8_t *)"mt/device/+", 11));
    CHECK(mqtt_utf8_valid((const uint8_t *)"\xc3\xa4", 2));           /* ä */
    CHECK(mqtt_utf8_valid((const uint8_t *)"\xf0\x9f\x8c\xa1", 4));   /* 🌡 */
    CHECK(!mqtt_utf8_valid((const uint8_t *)"a\0b", 3));
    CHECK(!mqtt_utf8_valid((const uint8_t *)"\xc3", 1));              /* cut */
    CHECK(!mqtt_utf8_valid((const uint8_t *)"\xc0\xaf", 2));          /* overlong */
    CHECK(!mqtt_utf8_valid((const uint8_t *)"\xed\xa0\x80", 3));      /* surrogate */
    CHECK(!mqtt_utf8_valid((const uint8_t *)"\xff", 1));

    const uint8_t b[] = { 0, 3, 'a', 'b', 'c', 0, 5, 'x' };
    size_t pos = 0;
    char out[8];
    CHECK_EQ_INT(mqtt_take_str(b, sizeof(b), &pos, out, sizeof(out)), 1);
    CHECK_EQ_STR(out, "abc");
    CHECK_EQ_INT(pos, 5);
    CHECK_EQ_INT(mqtt_take_str(b, sizeof(b), &pos, out, sizeof(out)), -1); /* truncated */
    pos = 0;
    CHECK_EQ_INT(mqtt_take_str(b, sizeof(b), &pos, out, 3), 0);           /* too long */
    CHECK_EQ_INT(pos, 5);
}

static void test_subscribe(void)
{
    /* id 0x1234, "mt/system/time" qos 0, "mt/#" qos 1 */
    const uint8_t s[] = { 0x12, 0x34,
                          0, 14, 'm', 't', '/', 's', 'y', 's', 't', 'e', 'm', '/', 't', 'i', 'm', 'e', 0,
                          0, 4, 'm', 't', '/', '#', 1 };
    size_t pos = 2;
    char f[64];
    CHECK_EQ_INT(mqtt_sub_next(s, sizeof(s), &pos, true, f, sizeof(f)), 1);
    CHECK_EQ_STR(f, "mt/system/time");
    CHECK_EQ_INT(mqtt_sub_next(s, sizeof(s), &pos, true, f, sizeof(f)), 1);
    CHECK_EQ_STR(f, "mt/#");
    CHECK_EQ_INT(mqtt_sub_next(s, sizeof(s), &pos, true, f, sizeof(f)), 2);
    /* QoS byte missing */
    pos = 2;
    CHECK_EQ_INT(mqtt_sub_next(s, 18 + 2, &pos, true, f, sizeof(f)), 1);
    pos = 2;
    CHECK_EQ_INT(mqtt_sub_next(s, 18, &pos, true, f, sizeof(f)), -1);
    /* UNSUBSCRIBE: no QoS bytes */
    const uint8_t u[] = { 0, 1, 0, 4, 'm', 't', '/', '#' };
    pos = 2;
    CHECK_EQ_INT(mqtt_sub_next(u, sizeof(u), &pos, false, f, sizeof(f)), 1);
    CHECK_EQ_STR(f, "mt/#");
    CHECK_EQ_INT(mqtt_sub_next(u, sizeof(u), &pos, false, f, sizeof(f)), 2);
    /* filter longer than the slot: reported, skipped */
    pos = 2;
    CHECK_EQ_INT(mqtt_sub_next(s, sizeof(s), &pos, true, f, 8), 0);
    CHECK_EQ_INT(mqtt_sub_next(s, sizeof(s), &pos, true, f, 8), 1);
    CHECK_EQ_STR(f, "mt/#");
}

static void test_publish_in(void)
{
    int qos;
    uint16_t pid;
    const uint8_t p0[] = { 0, 1, 'x', 'h', 'i' };
    CHECK(mqtt_parse_publish(0x00, p0, sizeof(p0), &qos, &pid));
    CHECK_EQ_INT(qos, 0);
    const uint8_t p1[] = { 0, 1, 'x', 0xAB, 0xCD, 'h', 'i' };
    CHECK(mqtt_parse_publish(0x02, p1, sizeof(p1), &qos, &pid));
    CHECK_EQ_INT(qos, 1);
    CHECK_EQ_INT(pid, 0xABCD);
    CHECK(mqtt_parse_publish(0x04 | 0x01, p1, sizeof(p1), &qos, &pid));
    CHECK_EQ_INT(qos, 2);
    CHECK(!mqtt_parse_publish(0x06, p1, sizeof(p1), &qos, &pid)); /* QoS 3 */
    CHECK(!mqtt_parse_publish(0x02, p1, 4, &qos, &pid));         /* no packet id */
    CHECK(!mqtt_parse_publish(0x00, p1, 2, &qos, &pid));         /* topic cut */
}

static void test_build(void)
{
    uint8_t out[64];
    size_t n = mqtt_build_publish(out, sizeof(out), "mt/system/time",
                                  "{\"time\":\"10:22PM\"}", 18, true);
    CHECK_EQ_INT(n, 2 + 2 + 14 + 18);
    CHECK_EQ_INT(n, mqtt_publish_size("mt/system/time", 18));
    CHECK_EQ_INT(out[0], 0x31);
    CHECK_EQ_INT(out[1], 34);
    CHECK(out[2] == 0 && out[3] == 14);
    CHECK(memcmp(out + 4, "mt/system/time", 14) == 0);
    CHECK(memcmp(out + 18, "{\"time\":\"10:22PM\"}", 18) == 0);
    /* empty retained payload (clears the topic) */
    n = mqtt_build_publish(out, sizeof(out), "mt/device/00:11:22:33:44:55", NULL, 0, false);
    CHECK_EQ_INT(n, 2 + 2 + 27);
    CHECK_EQ_INT(out[0], 0x30);
    /* too small */
    CHECK_EQ_INT(mqtt_build_publish(out, 10, "mt/system/time", "x", 1, false), 0);

    /* round trip through the framer */
    uint8_t type, flags;
    size_t hl, bl;
    n = mqtt_build_publish(out, sizeof(out), "a/b", "xyz", 3, true);
    CHECK_EQ_INT(mqtt_frame(out, n, &type, &flags, &hl, &bl), MQTT_FRAME_OK);
    CHECK_EQ_INT(type, MQTT_PUBLISH);
    CHECK_EQ_INT(flags, 1);
    CHECK_EQ_INT(hl + bl, n);

    const uint8_t ack[] = { 0, MQTT_CONNACK_UNAVAILABLE };
    n = mqtt_build(out, sizeof(out), MQTT_CONNACK, 0, ack, 2);
    CHECK_EQ_INT(n, 4);
    CHECK(out[0] == 0x20 && out[1] == 2 && out[2] == 0 && out[3] == 3);
    n = mqtt_build(out, sizeof(out), MQTT_PINGRESP, 0, NULL, 0);
    CHECK(n == 2 && out[0] == 0xD0 && out[1] == 0);

    /* a 300-byte payload needs a two-byte length */
    static uint8_t big[400];
    static char payload[300];
    memset(payload, 'p', sizeof(payload));
    n = mqtt_build_publish(big, sizeof(big), "t", payload, sizeof(payload), false);
    CHECK_EQ_INT(n, 1 + 2 + 2 + 1 + 300);
    CHECK_EQ_INT(n, mqtt_publish_size("t", 300));
}

static void test_topics(void)
{
    /* the fake's topic_matches() cases */
    CHECK(mqtt_topic_matches("mt/system/time", "mt/system/time"));
    CHECK(!mqtt_topic_matches("mt/system/time", "mt/system/info"));
    CHECK(mqtt_topic_matches("mt/#", "mt/system/time"));
    CHECK(mqtt_topic_matches("mt/#", "mt/device/7c:df:a1:a4:8f:44"));
    CHECK(mqtt_topic_matches("#", "mt/system/time"));
    CHECK(mqtt_topic_matches("mt/device/+", "mt/device/7c:df:a1:a4:8f:44"));
    CHECK(!mqtt_topic_matches("mt/device/+", "mt/system/time"));
    CHECK(!mqtt_topic_matches("mt/device/+", "mt/device/a/b"));
    CHECK(!mqtt_topic_matches("mt/device/+", "mt/device"));
    CHECK(mqtt_topic_matches("mt/+/time", "mt/system/time"));
    CHECK(mqtt_topic_matches("+/+/+", "mt/system/time"));
    CHECK(!mqtt_topic_matches("+/+", "mt/system/time"));
    CHECK(!mqtt_topic_matches("mt/system", "mt/system/time"));
    CHECK(!mqtt_topic_matches("mt/system/time/x", "mt/system/time"));
    CHECK(mqtt_topic_matches("mt/system/#", "mt/system"));  /* parent level */
    CHECK(!mqtt_topic_matches("mt/sys", "mt/system"));
    CHECK(!mqtt_topic_matches("mt/system", "mt/sys"));
    CHECK(mqtt_topic_matches("mt/device/+", "mt/device/"));  /* empty level */

    CHECK(mqtt_filter_valid("mt/#"));
    CHECK(mqtt_filter_valid("#"));
    CHECK(mqtt_filter_valid("+"));
    CHECK(mqtt_filter_valid("mt/device/+"));
    CHECK(mqtt_filter_valid("mt/+/time"));
    CHECK(mqtt_filter_valid("mt//x"));
    CHECK(!mqtt_filter_valid(""));
    CHECK(!mqtt_filter_valid("mt/#/x"));
    CHECK(!mqtt_filter_valid("mt#"));
    CHECK(!mqtt_filter_valid("mt/dev+"));
    CHECK(!mqtt_filter_valid("mt/++"));
}

int main(void)
{
    test_length();
    test_frame();
    test_connect();
    test_strings();
    test_subscribe();
    test_publish_in();
    test_build();
    test_topics();

    printf("%s: %d checks, %d failures\n",
           s_failures ? "FAILED" : "OK", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
