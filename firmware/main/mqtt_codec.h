/*
 * mqtt_codec.h — the MQTT 3.1.1 wire format the server's broker needs
 * (docs/server-protocol.md section 4a): fixed-header framing with the
 * packet cap, CONNECT / SUBSCRIBE / UNSUBSCRIBE / PUBLISH parsing, packet
 * builders, topic-filter validation and matching (`+`, `#`).
 *
 * Pure C, no ESP-IDF: host unit-tested (test/host/test_mqtt_codec.c).
 * Behaviour mirrors MonkeyTester-Esp32-Server/fake_mqtt.py, the fake
 * server's broker that tests run against when no board is attached.
 */
#ifndef MQTT_CODEC_H_
#define MQTT_CODEC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Largest remaining length a client may send (fake_mqtt MAX_PACKET_BYTES). */
#define MQTT_MAX_PACKET    4096
/* Fixed header: 1 type byte + up to 4 length bytes. */
#define MQTT_MAX_HEADER    5
#define MQTT_CLIENT_ID_MAX 24   /* kept for logging, incl. NUL (longer ids are cut) */

/* Packet types. */
enum {
    MQTT_CONNECT = 1, MQTT_CONNACK, MQTT_PUBLISH, MQTT_PUBACK, MQTT_PUBREC,
    MQTT_PUBREL, MQTT_PUBCOMP, MQTT_SUBSCRIBE, MQTT_SUBACK, MQTT_UNSUBSCRIBE,
    MQTT_UNSUBACK, MQTT_PINGREQ, MQTT_PINGRESP, MQTT_DISCONNECT,
};

/* CONNACK return codes. */
enum {
    MQTT_CONNACK_ACCEPTED = 0,
    MQTT_CONNACK_BAD_PROTOCOL = 1,
    MQTT_CONNACK_ID_REJECTED = 2,
    MQTT_CONNACK_UNAVAILABLE = 3,
};

#define MQTT_SUBACK_FAILURE 0x80

/* Remaining-length encoding into out (4 bytes room). Returns bytes used,
 * 0 if n is above the MQTT maximum (268435455). */
size_t mqtt_encode_len(size_t n, uint8_t out[4]);

typedef enum {
    MQTT_FRAME_NEED_MORE = 0, /* not a whole packet yet */
    MQTT_FRAME_OK,            /* *type, *flags, *hdr_len, *body_len set */
    MQTT_FRAME_BAD_LENGTH,    /* more than 4 length bytes */
    MQTT_FRAME_TOO_LARGE,     /* remaining length > MQTT_MAX_PACKET */
} mqtt_frame_t;

/* Look at buf[0..len) (a client's receive buffer). OK when a whole packet
 * is there: header hdr_len bytes, then body_len bytes. TOO_LARGE is
 * reported as soon as the length is known (the packet is never buffered). */
mqtt_frame_t mqtt_frame(const uint8_t *buf, size_t len, uint8_t *type,
                        uint8_t *flags, size_t *hdr_len, size_t *body_len);

/* Is s[0..n) valid UTF-8 without NUL (MQTT-1.5.3)? */
bool mqtt_utf8_valid(const uint8_t *s, size_t n);

/* Read a length-prefixed string at body[*pos] into out (cap bytes incl.
 * NUL). Returns 1 on success, 0 if it did not fit into out (out holds
 * the cut start, *pos advanced past the whole string), -1 if truncated or not UTF-8 (protocol error). */
int mqtt_take_str(const uint8_t *body, size_t n, size_t *pos, char *out, size_t cap);

typedef struct {
    bool     proto_ok;  /* "MQTT" level 4 */
    uint16_t keepalive; /* seconds, 0 = none */
    char     client_id[MQTT_CLIENT_ID_MAX];
} mqtt_connect_t;

/* Parse a CONNECT body. False = protocol error (drop the connection);
 * true with !proto_ok = answer CONNACK 1 and close. */
bool mqtt_parse_connect(const uint8_t *body, size_t n, mqtt_connect_t *out);

/* SUBSCRIBE / UNSUBSCRIBE: the packet id (first two bytes) and the topic
 * list. mqtt_sub_next reads the next filter (SUBSCRIBE: plus its QoS
 * byte). Returns 1 = a filter in out, 0 = filter too long for out (skipped,
 * answer it with a failure), 2 = no more filters, -1 = protocol error. */
int mqtt_sub_next(const uint8_t *body, size_t n, size_t *pos, bool with_qos,
                  char *out, size_t cap);

/* PUBLISH from a client: the QoS (from the flags) and, for QoS 1/2, the
 * packet id to acknowledge. False = protocol error. */
bool mqtt_parse_publish(uint8_t flags, const uint8_t *body, size_t n,
                        int *qos, uint16_t *packet_id);

/* MQTT 3.1.1 topic filter matching: `+` one level, `#` the rest. */
bool mqtt_topic_matches(const char *filter, const char *topic);

/* Valid filter: not empty, `#` only as the whole last level, `+` only as
 * a whole level. */
bool mqtt_filter_valid(const char *filter);

/* Build a packet with a body into out. Return the length, 0 if cap is too
 * small. */
size_t mqtt_build(uint8_t *out, size_t cap, uint8_t type, uint8_t flags,
                  const uint8_t *body, size_t body_len);
/* PUBLISH, QoS 0 (no packet id). */
size_t mqtt_build_publish(uint8_t *out, size_t cap, const char *topic,
                          const void *payload, size_t payload_len, bool retain);
/* Bytes mqtt_build_publish needs. */
size_t mqtt_publish_size(const char *topic, size_t payload_len);

#ifdef __cplusplus
}
#endif

#endif /* MQTT_CODEC_H_ */
