/*
 * server_core.c — the server's pure logic. See server_core.h and
 * docs/server-protocol.md. Host unit-tested (test/host/run.sh).
 */

#include "server_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ═══════════════════════ minimal JSON reader ═══════════════════════ */
/*
 * Just enough JSON for POST /report: one object of scalar fields. Nested
 * values of unknown fields are skipped (depth-limited). Strict grammar.
 */

typedef struct {
    const char *p;
} jr_t;

#define JR_MAX_DEPTH 8

static void jr_ws(jr_t *j)
{
    while (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r') {
        j->p++;
    }
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static bool jr_hex4(const char *p, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hexval(p[i]);
        if (h < 0) {
            return false;
        }
        v = (v << 4) | (unsigned)h;
    }
    *out = v;
    return true;
}

/* Append one byte; remembers overflow instead of writing past cap. */
static void put_byte(char *out, size_t cap, size_t *n, bool *trunc, char c)
{
    if (out == NULL) {
        return;
    }
    if (*n + 1 < cap) {
        out[(*n)++] = c;
    } else {
        *trunc = true;
    }
}

static void put_utf8(char *out, size_t cap, size_t *n, bool *trunc, unsigned cp)
{
    if (cp < 0x80) {
        put_byte(out, cap, n, trunc, (char)cp);
    } else if (cp < 0x800) {
        put_byte(out, cap, n, trunc, (char)(0xC0 | (cp >> 6)));
        put_byte(out, cap, n, trunc, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        put_byte(out, cap, n, trunc, (char)(0xE0 | (cp >> 12)));
        put_byte(out, cap, n, trunc, (char)(0x80 | ((cp >> 6) & 0x3F)));
        put_byte(out, cap, n, trunc, (char)(0x80 | (cp & 0x3F)));
    } else {
        put_byte(out, cap, n, trunc, (char)(0xF0 | (cp >> 18)));
        put_byte(out, cap, n, trunc, (char)(0x80 | ((cp >> 12) & 0x3F)));
        put_byte(out, cap, n, trunc, (char)(0x80 | ((cp >> 6) & 0x3F)));
        put_byte(out, cap, n, trunc, (char)(0x80 | (cp & 0x3F)));
    }
}

/* String at j->p (must be '"'). out may be NULL (skip). *trunc is set
 * when the decoded string did not fit cap-1 bytes. */
static bool jr_string(jr_t *j, char *out, size_t cap, bool *trunc)
{
    if (*j->p != '"') {
        return false;
    }
    j->p++;
    size_t n = 0;
    bool tr = false;
    for (;;) {
        unsigned char c = (unsigned char)*j->p;
        if (c == '\0' || c < 0x20) {
            return false;
        }
        j->p++;
        if (c == '"') {
            break;
        }
        if (c != '\\') {
            put_byte(out, cap, &n, &tr, (char)c);
            continue;
        }
        char e = *j->p++;
        switch (e) {
        case '"': put_byte(out, cap, &n, &tr, '"'); break;
        case '\\': put_byte(out, cap, &n, &tr, '\\'); break;
        case '/': put_byte(out, cap, &n, &tr, '/'); break;
        case 'b': put_byte(out, cap, &n, &tr, '\b'); break;
        case 'f': put_byte(out, cap, &n, &tr, '\f'); break;
        case 'n': put_byte(out, cap, &n, &tr, '\n'); break;
        case 'r': put_byte(out, cap, &n, &tr, '\r'); break;
        case 't': put_byte(out, cap, &n, &tr, '\t'); break;
        case 'u': {
            unsigned cp;
            if (!jr_hex4(j->p, &cp)) {
                return false;
            }
            j->p += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && j->p[0] == '\\' &&
                j->p[1] == 'u') {
                unsigned lo;
                if (jr_hex4(j->p + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                    j->p += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
            }
            if (cp >= 0xD800 && cp <= 0xDFFF) {
                cp = '?'; /* lone surrogate */
            }
            put_utf8(out, cap, &n, &tr, cp);
            break;
        }
        default:
            return false;
        }
    }
    if (out != NULL && cap > 0) {
        out[n] = '\0';
    }
    if (trunc) {
        *trunc = tr;
    }
    return true;
}

/* Strict JSON number. */
static bool jr_number(jr_t *j, double *out)
{
    const char *s = j->p, *p = s;
    if (*p == '-') {
        p++;
    }
    if (*p == '0') {
        p++;
    } else if (*p >= '1' && *p <= '9') {
        while (*p >= '0' && *p <= '9') {
            p++;
        }
    } else {
        return false;
    }
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9')) {
            return false;
        }
        while (*p >= '0' && *p <= '9') {
            p++;
        }
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') {
            p++;
        }
        if (!(*p >= '0' && *p <= '9')) {
            return false;
        }
        while (*p >= '0' && *p <= '9') {
            p++;
        }
    }
    char tmp[40];
    size_t len = (size_t)(p - s);
    if (len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    double v = strtod(tmp, NULL);
    if (!isfinite(v)) {
        return false;
    }
    *out = v;
    j->p = p;
    return true;
}

static bool jr_lit(jr_t *j, const char *lit)
{
    size_t n = strlen(lit);
    if (strncmp(j->p, lit, n) != 0) {
        return false;
    }
    j->p += n;
    return true;
}

static bool jr_skip_value(jr_t *j, int depth);

static bool jr_skip_container(jr_t *j, int depth, char close, bool obj)
{
    if (depth >= JR_MAX_DEPTH) {
        return false;
    }
    j->p++;
    jr_ws(j);
    if (*j->p == close) {
        j->p++;
        return true;
    }
    for (;;) {
        jr_ws(j);
        if (obj) {
            if (!jr_string(j, NULL, 0, NULL)) {
                return false;
            }
            jr_ws(j);
            if (*j->p++ != ':') {
                return false;
            }
            jr_ws(j);
        }
        if (!jr_skip_value(j, depth + 1)) {
            return false;
        }
        jr_ws(j);
        if (*j->p == ',') {
            j->p++;
            continue;
        }
        if (*j->p == close) {
            j->p++;
            return true;
        }
        return false;
    }
}

static bool jr_skip_value(jr_t *j, int depth)
{
    double d;
    switch (*j->p) {
    case '"': return jr_string(j, NULL, 0, NULL);
    case '{': return jr_skip_container(j, depth, '}', true);
    case '[': return jr_skip_container(j, depth, ']', false);
    case 't': return jr_lit(j, "true");
    case 'f': return jr_lit(j, "false");
    case 'n': return jr_lit(j, "null");
    default:  return jr_number(j, &d);
    }
}

/* ═══════════════════════ POST /report ═══════════════════════ */

bool server_mac_normalize(const char *in, size_t len, char *out)
{
    if (len != SERVER_MAC_STR_LEN) {
        return false;
    }
    for (size_t i = 0; i < SERVER_MAC_STR_LEN; i++) {
        char c = in[i];
        if (i % 3 == 2) {
            if (c != ':') {
                return false;
            }
            out[i] = ':';
            continue;
        }
        if (hexval(c) < 0) {
            return false;
        }
        out[i] = (c >= 'A' && c <= 'F') ? (char)(c - 'A' + 'a') : c;
    }
    out[SERVER_MAC_STR_LEN] = '\0';
    return true;
}

static bool is_int_in(double v, double lo, double hi)
{
    return v == floor(v) && v >= lo && v <= hi;
}

bool server_report_parse(const char *json, server_report_t *out, const char **err)
{
    static const char *dummy;
    if (err == NULL) {
        err = &dummy;
    }
    memset(out, 0, sizeof(*out));
    out->interval_s = 3;

    bool have_proto = false, have_mac = false, have_ok = false;
    double proto = 0;

    jr_t j = { json };
    jr_ws(&j);
    if (*j.p != '{') {
        *err = "body is not a JSON object";
        return false;
    }
    j.p++;
    jr_ws(&j);
    if (*j.p == '}') {
        j.p++;
    } else {
        for (;;) {
            char key[24];
            bool trunc = false;
            jr_ws(&j);
            if (!jr_string(&j, key, sizeof(key), &trunc)) {
                *err = "invalid json";
                return false;
            }
            if (trunc) {
                key[0] = '\0'; /* unknown (long) key */
            }
            jr_ws(&j);
            if (*j.p++ != ':') {
                *err = "invalid json";
                return false;
            }
            jr_ws(&j);

            char c = *j.p;
            bool is_str = c == '"';
            bool is_null = c == 'n';
            bool is_bool = c == 't' || c == 'f';
            bool is_num = c == '-' || (c >= '0' && c <= '9');
            double num = 0;

            if (strcmp(key, "mac") == 0 || strcmp(key, "device") == 0 ||
                strcmp(key, "ip") == 0 || strcmp(key, "fw") == 0) {
                if (!is_str) {
                    *err = "string field has the wrong type";
                    return false;
                }
                char tmp[SERVER_IP_MAX + 8];
                if (!jr_string(&j, tmp, sizeof(tmp), &trunc)) {
                    *err = "invalid json";
                    return false;
                }
                if (key[0] == 'm') {
                    if (trunc || !server_mac_normalize(tmp, strlen(tmp), out->mac)) {
                        *err = "bad mac";
                        return false;
                    }
                    have_mac = true;
                } else {
                    char *dst = key[0] == 'd' ? out->device
                              : key[0] == 'i' ? out->ip : out->fw;
                    size_t cap = key[0] == 'd' ? SERVER_DEVICE_MAX
                               : key[0] == 'i' ? SERVER_IP_MAX : SERVER_FW_MAX;
                    if (trunc || strlen(tmp) >= cap) {
                        *err = "string field too long";
                        return false;
                    }
                    strcpy(dst, tmp);
                }
            } else if (strcmp(key, "proto") == 0 ||
                       strcmp(key, "interval_s") == 0 ||
                       strcmp(key, "err") == 0) {
                if (!is_num || !jr_number(&j, &num)) {
                    *err = "integer field has the wrong type";
                    return false;
                }
                if (key[0] == 'p') {
                    proto = num;
                    have_proto = true;
                } else if (key[0] == 'i') {
                    if (!is_int_in(num, 1, 86400)) {
                        *err = "bad interval_s";
                        return false;
                    }
                    out->interval_s = (int)num;
                } else {
                    if (!is_int_in(num, -2147483647.0, 2147483647.0)) {
                        *err = "bad err";
                        return false;
                    }
                    out->err = (int)num;
                }
            } else if (strcmp(key, "temperature_c") == 0) {
                if (is_null && jr_lit(&j, "null")) {
                    out->has_temp = false;
                } else if (is_num && jr_number(&j, &num) &&
                           num > -1000.0 && num < 1000.0) {
                    out->has_temp = true;
                    out->temperature_c = (float)num;
                } else {
                    *err = "bad temperature_c";
                    return false;
                }
            } else if (strcmp(key, "ok") == 0) {
                if (!is_bool) {
                    *err = "ok must be a bool";
                    return false;
                }
                out->ok = c == 't';
                have_ok = true;
                if (!jr_lit(&j, out->ok ? "true" : "false")) {
                    *err = "invalid json";
                    return false;
                }
            } else if (!jr_skip_value(&j, 1)) {
                *err = "invalid json";
                return false;
            }

            jr_ws(&j);
            if (*j.p == ',') {
                j.p++;
                continue;
            }
            if (*j.p == '}') {
                j.p++;
                break;
            }
            *err = "invalid json";
            return false;
        }
    }
    jr_ws(&j);
    if (*j.p != '\0') {
        *err = "invalid json";
        return false;
    }
    if (!have_proto) {
        *err = "missing proto";
        return false;
    }
    if (proto != SERVER_PROTO) {
        *err = "unsupported proto";
        return false;
    }
    if (!have_mac) {
        *err = "missing mac";
        return false;
    }
    if (!have_ok) {
        out->ok = out->has_temp;
    }
    return true;
}

/* ═══════════════════════ registry ═══════════════════════ */

void server_registry_clear(server_registry_t *reg)
{
    memset(reg, 0, sizeof(*reg));
}

int server_registry_count(const server_registry_t *reg)
{
    int n = 0;
    for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
        n += reg->s[i].used;
    }
    return n;
}

int server_registry_find(const server_registry_t *reg, const char *mac)
{
    for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
        if (reg->s[i].used && strcmp(reg->s[i].mac, mac) == 0) {
            return i;
        }
    }
    return -1;
}

bool server_sensor_online(const server_sensor_t *s, server_now_t now)
{
    if (!s->used || !s->seen) {
        return false;
    }
    int64_t limit_s = (int64_t)SERVER_ONLINE_FACTOR * s->interval_s;
    if (limit_s < SERVER_ONLINE_MIN_S) {
        limit_s = SERVER_ONLINE_MIN_S;
    }
    return now.up_ms - s->seen_up_ms < limit_s * 1000;
}

int64_t server_sensor_age_ms(const server_sensor_t *s, server_now_t now)
{
    int64_t age;
    if (s->seen) {
        age = now.up_ms - s->seen_up_ms;
    } else if (now.epoch_ms > 0 && s->seen_epoch_ms > 0) {
        age = now.epoch_ms - s->seen_epoch_ms;
        if (age < now.up_ms) {
            age = now.up_ms; /* not seen since boot: at least the uptime */
        }
    } else {
        age = now.up_ms;
    }
    return age < 0 ? 0 : age;
}

int64_t server_sensor_last_seen_ms(const server_sensor_t *s, server_now_t now)
{
    if (now.epoch_ms <= 0) {
        return 0;
    }
    if (s->seen_epoch_ms > 0) {
        return s->seen_epoch_ms;
    }
    if (s->seen) {
        /* Reported before the first sync: derive it from the uptime. */
        return now.epoch_ms - (now.up_ms - s->seen_up_ms);
    }
    return 0;
}

static void history_add(server_sensor_t *s, int64_t up_ms, float temp)
{
    uint32_t sec = (uint32_t)(up_ms / 1000);
    uint32_t minute = sec / SERVER_HISTORY_STEP_S;
    server_point_t *p = &s->hist[minute % SERVER_HISTORY_POINTS];
    p->t = sec + 1;
    p->temp = temp;
}

/* The point for minute m, or NULL (empty / overwritten by a newer one). */
static const server_point_t *history_at(const server_sensor_t *s, int64_t m)
{
    if (m < 0) {
        return NULL;
    }
    const server_point_t *p = &s->hist[m % SERVER_HISTORY_POINTS];
    if (p->t == 0 || (int64_t)((p->t - 1) / SERVER_HISTORY_STEP_S) != m) {
        return NULL;
    }
    return p;
}

int server_sensor_history_count(const server_sensor_t *s, server_now_t now)
{
    int64_t now_min = now.up_ms / 1000 / SERVER_HISTORY_STEP_S;
    int n = 0;
    for (int64_t m = now_min - SERVER_HISTORY_POINTS + 1; m <= now_min; m++) {
        n += history_at(s, m) != NULL;
    }
    return n;
}

static void sensor_set_fields(server_sensor_t *s, const server_report_t *rep)
{
    strcpy(s->device, rep->device);
    strcpy(s->ip, rep->ip);
    strcpy(s->fw, rep->fw);
    s->interval_s    = rep->interval_s;
    s->has_temp      = rep->has_temp;
    s->temperature_c = rep->has_temp ? rep->temperature_c : 0.0f;
    s->ok            = rep->ok;
    s->err           = rep->err;
}

server_report_result_t server_registry_report(server_registry_t *reg,
                                        const server_report_t *rep,
                                        server_now_t now,
                                        server_report_outcome_t *out)
{
    memset(out, 0, sizeof(*out));
    int slot = server_registry_find(reg, rep->mac);
    if (slot < 0) {
        for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
            if (!reg->s[i].used) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        /* Full: evict the sensor that has been offline the longest. */
        int64_t worst = -1;
        for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
            const server_sensor_t *s = &reg->s[i];
            if (server_sensor_online(s, now)) {
                continue;
            }
            int64_t age = server_sensor_age_ms(s, now);
            if (age > worst) {
                worst = age;
                slot = i;
            }
        }
        if (slot < 0) {
            out->slot = -1;
            return SERVER_REPORT_FULL;
        }
        out->evicted = true;
        strcpy(out->evicted_mac, reg->s[slot].mac);
        memset(&reg->s[slot], 0, sizeof(reg->s[slot]));
    }

    server_sensor_t *s = &reg->s[slot];
    if (!s->used) {
        memset(s, 0, sizeof(*s));
        s->used = true;
        strcpy(s->mac, rep->mac);
        out->registered = true;
    }
    sensor_set_fields(s, rep);
    s->seen = true;
    s->seen_up_ms = now.up_ms;
    s->seen_epoch_ms = now.epoch_ms > 0 ? now.epoch_ms : 0;
    if (rep->ok && rep->has_temp) {
        history_add(s, now.up_ms, rep->temperature_c);
    }

    out->slot = slot;
    out->persist = out->registered ||
                   now.up_ms - s->persisted_up_ms >= SERVER_PERSIST_EVERY_MS;
    return SERVER_REPORT_STORED;
}

void server_registry_mark_persisted(server_registry_t *reg, int slot, int64_t up_ms)
{
    if (slot >= 0 && slot < SERVER_MAX_SENSORS) {
        reg->s[slot].persisted_up_ms = up_ms;
    }
}

bool server_registry_forget(server_registry_t *reg, const char *mac)
{
    int slot = server_registry_find(reg, mac);
    if (slot < 0) {
        return false;
    }
    memset(&reg->s[slot], 0, sizeof(reg->s[slot]));
    return true;
}

/* ═══════════════════════ NVS record ═══════════════════════ */

void server_nvs_key(const char *mac, char *key)
{
    size_t n = 0;
    key[n++] = 's';
    for (const char *p = mac; *p && n < SERVER_NVS_KEY_MAX - 1; p++) {
        if (*p != ':') {
            key[n++] = *p;
        }
    }
    key[n] = '\0';
}

void server_sensor_to_persist(const server_sensor_t *s, server_now_t now,
                           server_persist_t *out)
{
    memset(out, 0, sizeof(*out));
    out->version       = SERVER_PERSIST_VERSION;
    out->has_temp      = s->has_temp;
    out->ok            = s->ok;
    out->interval_s    = s->interval_s;
    out->err           = s->err;
    out->temperature_c = s->temperature_c;
    out->last_seen_ms  = server_sensor_last_seen_ms(s, now);
    if (out->last_seen_ms == 0) {
        out->last_seen_ms = s->seen_epoch_ms; /* keep what we know */
    }
    strcpy(out->mac, s->mac);
    strcpy(out->device, s->device);
    strcpy(out->ip, s->ip);
    strcpy(out->fw, s->fw);
}

static bool str_ok(const char *s, size_t cap)
{
    return memchr(s, '\0', cap) != NULL;
}

bool server_registry_restore(server_registry_t *reg, const server_persist_t *p)
{
    char mac[SERVER_MAC_STR_LEN + 1];
    if (p->version != SERVER_PERSIST_VERSION || !str_ok(p->mac, sizeof(p->mac)) ||
        !str_ok(p->device, sizeof(p->device)) || !str_ok(p->ip, sizeof(p->ip)) ||
        !str_ok(p->fw, sizeof(p->fw)) ||
        !server_mac_normalize(p->mac, strlen(p->mac), mac) ||
        server_registry_find(reg, mac) >= 0) {
        return false;
    }
    for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
        server_sensor_t *s = &reg->s[i];
        if (s->used) {
            continue;
        }
        memset(s, 0, sizeof(*s));
        s->used = true;
        strcpy(s->mac, mac);
        strcpy(s->device, p->device);
        strcpy(s->ip, p->ip);
        strcpy(s->fw, p->fw);
        s->interval_s = p->interval_s > 0 ? p->interval_s : 3;
        s->has_temp = p->has_temp != 0;
        s->temperature_c = p->temperature_c;
        s->ok = p->ok != 0;
        s->err = p->err;
        s->seen = false;
        s->seen_epoch_ms = p->last_seen_ms > 0 ? p->last_seen_ms : 0;
        s->persisted_up_ms = 0; /* in NVS already */
        return true;
    }
    return false;
}

/* ═══════════════════════ JSON ═══════════════════════ */

typedef struct {
    char  *buf;
    size_t cap;
    size_t n;
    bool   over;
} jw_t;

static void jw_raw(jw_t *w, const char *s)
{
    size_t len = strlen(s);
    if (w->over || w->n + len + 1 > w->cap) {
        w->over = true;
        return;
    }
    memcpy(w->buf + w->n, s, len + 1);
    w->n += len;
}

static void jw_fmt_ll(jw_t *w, long long v)
{
    char t[24];
    snprintf(t, sizeof(t), "%lld", v);
    jw_raw(w, t);
}

static void jw_str(jw_t *w, const char *s)
{
    char esc[SERVER_IP_MAX * 6 + 1];
    server_json_escape(s, esc, sizeof(esc));
    jw_raw(w, "\"");
    jw_raw(w, esc);
    jw_raw(w, "\"");
}

static size_t jw_done(jw_t *w)
{
    if (w->over) {
        if (w->cap) {
            w->buf[0] = '\0';
        }
        return 0;
    }
    return w->n;
}

bool server_json_escape(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    if (cap == 0) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        char tmp[8];
        const char *rep = NULL;
        if (*p == '"') {
            rep = "\\\"";
        } else if (*p == '\\') {
            rep = "\\\\";
        } else if (*p == '\n') {
            rep = "\\n";
        } else if (*p == '\r') {
            rep = "\\r";
        } else if (*p == '\t') {
            rep = "\\t";
        } else if (*p < 0x20) {
            snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
            rep = tmp;
        }
        if (rep == NULL) {
            if (n + 2 > cap) {
                out[n] = '\0';
                return false;
            }
            out[n++] = (char)*p;
        } else {
            size_t l = strlen(rep);
            if (n + l + 1 > cap) {
                out[n] = '\0';
                return false;
            }
            memcpy(out + n, rep, l);
            n += l;
        }
    }
    out[n] = '\0';
    return true;
}

void server_format_temp(float t, char *buf, size_t cap)
{
    snprintf(buf, cap, "%.3f", (double)t);
    char *dot = strchr(buf, '.');
    if (dot == NULL) {
        return;
    }
    char *end = buf + strlen(buf) - 1;
    while (end > dot + 1 && *end == '0') {
        *end-- = '\0';
    }
    if (strcmp(buf, "-0.0") == 0) {
        snprintf(buf, cap, "0.0");
    }
}

static void jw_device(jw_t *w, const server_sensor_t *s, server_now_t now,
                      const float *ovr)
{
    char t[24];
    jw_raw(w, "{\"mac\":");
    jw_str(w, s->mac);
    jw_raw(w, ",\"device\":");
    jw_str(w, s->device);
    jw_raw(w, ",\"ip\":");
    jw_str(w, s->ip);
    jw_raw(w, ",\"fw\":");
    jw_str(w, s->fw);
    jw_raw(w, server_sensor_online(s, now) ? ",\"online\":true" : ",\"online\":false");
    jw_raw(w, ",\"age_s\":");
    jw_fmt_ll(w, (long long)(server_sensor_age_ms(s, now) / 1000));
    jw_raw(w, ",\"last_seen_ms\":");
    jw_fmt_ll(w, (long long)server_sensor_last_seen_ms(s, now));
    jw_raw(w, ",\"temperature_c\":");
    if (ovr != NULL) {
        server_format_temp(*ovr, t, sizeof(t));
        jw_raw(w, t);
        jw_raw(w, ",\"ok\":true,\"err\":0}");
        return;
    }
    if (s->has_temp) {
        server_format_temp(s->temperature_c, t, sizeof(t));
        jw_raw(w, t);
    } else {
        jw_raw(w, "null");
    }
    jw_raw(w, s->ok ? ",\"ok\":true,\"err\":" : ",\"ok\":false,\"err\":");
    jw_fmt_ll(w, s->err);
    jw_raw(w, "}");
}

size_t server_json_device(const server_sensor_t *s, server_now_t now,
                       const float *temp_override, char *buf, size_t cap)
{
    jw_t w = { buf, cap, 0, false };
    jw_device(&w, s, now, temp_override);
    return jw_done(&w);
}

size_t server_json_devices(const server_registry_t *reg, server_now_t now,
                        const float *temp_override, char *buf, size_t cap)
{
    int idx[SERVER_MAX_SENSORS];
    int n = 0;
    for (int i = 0; i < SERVER_MAX_SENSORS; i++) {
        if (reg->s[i].used) {
            idx[n++] = i;
        }
    }
    /* Insertion sort by mac (n <= 16). */
    for (int i = 1; i < n; i++) {
        int v = idx[i], k = i - 1;
        while (k >= 0 && strcmp(reg->s[idx[k]].mac, reg->s[v].mac) > 0) {
            idx[k + 1] = idx[k];
            k--;
        }
        idx[k + 1] = v;
    }
    jw_t w = { buf, cap, 0, false };
    jw_raw(&w, "[");
    for (int i = 0; i < n; i++) {
        if (i) {
            jw_raw(&w, ",");
        }
        jw_device(&w, &reg->s[idx[i]], now, temp_override);
    }
    jw_raw(&w, "]");
    return jw_done(&w);
}

size_t server_json_history(const server_sensor_t *s, server_now_t now,
                        const float *temp_override, char *buf, size_t cap)
{
    jw_t w = { buf, cap, 0, false };
    char t[24];
    jw_raw(&w, "{\"mac\":");
    jw_str(&w, s->mac);
    jw_raw(&w, ",\"interval_s\":");
    jw_fmt_ll(&w, SERVER_HISTORY_STEP_S);
    jw_raw(&w, ",\"readings\":[");
    int64_t now_s = now.up_ms / 1000;
    int64_t now_min = now_s / SERVER_HISTORY_STEP_S;
    bool first = true;
    for (int64_t m = now_min - SERVER_HISTORY_POINTS + 1; m <= now_min; m++) {
        const server_point_t *p = history_at(s, m);
        if (p == NULL) {
            continue;
        }
        int64_t at_s = (int64_t)p->t - 1;
        int64_t age_s = now_s - at_s;
        if (age_s < 0) {
            age_s = 0;
        }
        int64_t ts_ms = now.epoch_ms > 0
                            ? now.epoch_ms - (now.up_ms - at_s * 1000) : 0;
        jw_raw(&w, first ? "{\"ts_ms\":" : ",{\"ts_ms\":");
        first = false;
        jw_fmt_ll(&w, (long long)ts_ms);
        jw_raw(&w, ",\"age_s\":");
        jw_fmt_ll(&w, (long long)age_s);
        jw_raw(&w, ",\"temperature_c\":");
        server_format_temp(temp_override ? *temp_override : p->temp, t, sizeof(t));
        jw_raw(&w, t);
        jw_raw(&w, "}");
    }
    jw_raw(&w, "]}");
    return jw_done(&w);
}

size_t server_json_info(const server_info_t *info, char *buf, size_t cap)
{
    jw_t w = { buf, cap, 0, false };
    jw_raw(&w, "{\"proto\":");
    jw_fmt_ll(&w, SERVER_PROTO);
    jw_raw(&w, ",\"role\":\"server\",\"device\":");
    jw_str(&w, info->device);
    jw_raw(&w, ",\"mac\":");
    jw_str(&w, info->mac);
    jw_raw(&w, ",\"fw\":");
    jw_str(&w, info->fw);
    jw_raw(&w, ",\"ip\":");
    jw_str(&w, info->ip);
    jw_raw(&w, info->time_synced ? ",\"time_synced\":true,\"sensors\":"
                                 : ",\"time_synced\":false,\"sensors\":");
    jw_fmt_ll(&w, info->sensors);
    if (info->mqtt_port >= 0) {  /* -1: release build, no broker, no field */
        jw_raw(&w, ",\"mqtt\":");
        jw_fmt_ll(&w, info->mqtt_port);
    }
    jw_raw(&w, "}");
    return jw_done(&w);
}

size_t server_format_clock12(int hour, int minute, char *buf, size_t cap)
{
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        hour = 0, minute = 0;
    }
    int h12 = hour % 12 == 0 ? 12 : hour % 12;
    int n = snprintf(buf, cap, "%d:%02d%s", h12, minute, hour < 12 ? "AM" : "PM");
    if (n < 0 || (size_t)n >= cap) {
        if (cap) {
            buf[0] = '\0';
        }
        return 0;
    }
    return (size_t)n;
}

size_t server_json_time(int hour, int minute, char *buf, size_t cap)
{
    char t[12];
    server_format_clock12(hour, minute, t, sizeof(t));
    int n = snprintf(buf, cap, "{\"time\":\"%s\"}", t);
    if (n < 0 || (size_t)n >= cap) {
        if (cap) {
            buf[0] = '\0';
        }
        return 0;
    }
    return (size_t)n;
}

size_t server_json_error(const char *msg, char *buf, size_t cap)
{
    jw_t w = { buf, cap, 0, false };
    jw_raw(&w, "{\"error\":");
    jw_str(&w, msg);
    jw_raw(&w, "}");
    return jw_done(&w);
}
