/*
 * mqtt_codec.c — MQTT 3.1.1 wire format for the server's broker. See
 * mqtt_codec.h. Pure C (host unit-tested, test/host/run.sh).
 */

#include "mqtt_codec.h"

#include <string.h>

size_t mqtt_encode_len(size_t n, uint8_t out[4])
{
    if (n > 268435455u) {
        return 0;
    }
    size_t i = 0;
    do {
        uint8_t b = n % 128;
        n /= 128;
        out[i++] = b | (n ? 0x80 : 0);
    } while (n);
    return i;
}

mqtt_frame_t mqtt_frame(const uint8_t *buf, size_t len, uint8_t *type,
                        uint8_t *flags, size_t *hdr_len, size_t *body_len)
{
    if (len < 2) {
        return MQTT_FRAME_NEED_MORE;
    }
    size_t rem = 0, mult = 1, i = 1;
    for (;;) {
        if (i > 4) {
            return MQTT_FRAME_BAD_LENGTH;
        }
        if (i >= len) {
            return MQTT_FRAME_NEED_MORE;
        }
        uint8_t b = buf[i++];
        rem += (size_t)(b & 0x7F) * mult;
        if (!(b & 0x80)) {
            break;
        }
        mult *= 128;
    }
    if (rem > MQTT_MAX_PACKET) {
        return MQTT_FRAME_TOO_LARGE;
    }
    if (len < i + rem) {
        return MQTT_FRAME_NEED_MORE;
    }
    *type = buf[0] >> 4;
    *flags = buf[0] & 0x0F;
    *hdr_len = i;
    *body_len = rem;
    return MQTT_FRAME_OK;
}

bool mqtt_utf8_valid(const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        size_t extra;
        uint32_t cp;
        if (c == 0) {
            return false;
        } else if (c < 0x80) {
            i++;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            extra = 1, cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2, cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3, cp = c & 0x07;
        } else {
            return false;
        }
        if (i + extra >= n) {
            return false;
        }
        for (size_t k = 1; k <= extra; k++) {
            if ((s[i + k] & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        /* overlong, surrogates, out of range */
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
            (extra == 3 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

int mqtt_take_str(const uint8_t *body, size_t n, size_t *pos, char *out, size_t cap)
{
    size_t i = *pos;
    if (i + 2 > n) {
        return -1;
    }
    size_t len = ((size_t)body[i] << 8) | body[i + 1];
    if (i + 2 + len > n) {
        return -1;
    }
    const uint8_t *s = body + i + 2;
    if (!mqtt_utf8_valid(s, len)) {
        return -1;
    }
    *pos = i + 2 + len;
    if (len + 1 > cap) {
        if (cap) {
            /* cut (may split a UTF-8 sequence: callers only log it) */
            memcpy(out, s, cap - 1);
            out[cap - 1] = '\0';
        }
        return 0;
    }
    memcpy(out, s, len);
    out[len] = '\0';
    return 1;
}

bool mqtt_parse_connect(const uint8_t *body, size_t n, mqtt_connect_t *out)
{
    memset(out, 0, sizeof(*out));
    size_t pos = 0;
    char name[8];
    int r = mqtt_take_str(body, n, &pos, name, sizeof(name));
    if (r < 0) {
        return false;
    }
    if (pos + 4 > n) {
        return false;
    }
    uint8_t level = body[pos];
    out->keepalive = (uint16_t)((body[pos + 2] << 8) | body[pos + 3]);
    pos += 4;
    out->proto_ok = r == 1 && strcmp(name, "MQTT") == 0 && level == 4;
    if (!out->proto_ok) {
        return true; /* CONNACK 1, the rest is not looked at */
    }
    r = mqtt_take_str(body, n, &pos, out->client_id, sizeof(out->client_id));
    if (r < 0) {
        return false;
    }
    /* r == 0: a longer id is kept cut; it is only a label for the log */
    /* will / username / password are not used (no auth, no wills) */
    return true;
}

int mqtt_sub_next(const uint8_t *body, size_t n, size_t *pos, bool with_qos,
                  char *out, size_t cap)
{
    if (*pos >= n) {
        return 2;
    }
    int r = mqtt_take_str(body, n, pos, out, cap);
    if (r < 0) {
        return -1;
    }
    if (with_qos) {
        if (*pos >= n) {
            return -1;
        }
        (*pos)++; /* requested QoS: every grant is QoS 0 */
    }
    return r;
}

bool mqtt_parse_publish(uint8_t flags, const uint8_t *body, size_t n,
                        int *qos, uint16_t *packet_id)
{
    *qos = (flags >> 1) & 3;
    *packet_id = 0;
    if (*qos == 3) {
        return false;
    }
    if (n < 2) {
        return false;
    }
    size_t tlen = ((size_t)body[0] << 8) | body[1];
    size_t pos = 2 + tlen;
    if (pos > n) {
        return false;
    }
    if (*qos) {
        if (pos + 2 > n) {
            return false;
        }
        *packet_id = (uint16_t)((body[pos] << 8) | body[pos + 1]);
    }
    return true;
}

bool mqtt_topic_matches(const char *f, const char *t)
{
    for (;;) {
        const char *fe = strchr(f, '/');
        const char *te = strchr(t, '/');
        size_t fl = fe ? (size_t)(fe - f) : strlen(f);
        size_t tl = te ? (size_t)(te - t) : strlen(t);
        if (fl == 1 && f[0] == '#') {
            return true;
        }
        if (!(fl == 1 && f[0] == '+') && (fl != tl || memcmp(f, t, fl) != 0)) {
            return false;
        }
        if (!fe && !te) {
            return true;
        }
        if (!fe) {
            return false; /* topic has more levels */
        }
        if (!te) {
            /* filter has more levels: only "x/#" also matches "x" */
            return strcmp(fe + 1, "#") == 0;
        }
        f = fe + 1;
        t = te + 1;
    }
}

bool mqtt_filter_valid(const char *f)
{
    if (f[0] == '\0') {
        return false;
    }
    const char *lvl = f;
    for (;;) {
        const char *e = strchr(lvl, '/');
        size_t l = e ? (size_t)(e - lvl) : strlen(lvl);
        for (size_t i = 0; i < l; i++) {
            if ((lvl[i] == '#' || lvl[i] == '+') && l != 1) {
                return false;
            }
        }
        if (l == 1 && lvl[0] == '#' && e != NULL) {
            return false; /* # must be last */
        }
        if (!e) {
            return true;
        }
        lvl = e + 1;
    }
}

size_t mqtt_build(uint8_t *out, size_t cap, uint8_t type, uint8_t flags,
                  const uint8_t *body, size_t body_len)
{
    uint8_t len[4];
    size_t ll = mqtt_encode_len(body_len, len);
    if (ll == 0 || 1 + ll + body_len > cap) {
        return 0;
    }
    out[0] = (uint8_t)((type << 4) | (flags & 0x0F));
    memcpy(out + 1, len, ll);
    if (body_len) {
        memcpy(out + 1 + ll, body, body_len);
    }
    return 1 + ll + body_len;
}

size_t mqtt_publish_size(const char *topic, size_t payload_len)
{
    uint8_t len[4];
    size_t body = 2 + strlen(topic) + payload_len;
    return 1 + mqtt_encode_len(body, len) + body;
}

size_t mqtt_build_publish(uint8_t *out, size_t cap, const char *topic,
                          const void *payload, size_t payload_len, bool retain)
{
    size_t tl = strlen(topic);
    if (tl > 0xFFFF) {
        return 0;
    }
    size_t body = 2 + tl + payload_len;
    uint8_t len[4];
    size_t ll = mqtt_encode_len(body, len);
    if (ll == 0 || 1 + ll + body > cap) {
        return 0;
    }
    uint8_t *p = out;
    *p++ = (uint8_t)((MQTT_PUBLISH << 4) | (retain ? 1 : 0));
    memcpy(p, len, ll);
    p += ll;
    *p++ = (uint8_t)(tl >> 8);
    *p++ = (uint8_t)tl;
    memcpy(p, topic, tl);
    p += tl;
    if (payload_len) {
        memcpy(p, payload, payload_len);
    }
    return 1 + ll + body;
}
