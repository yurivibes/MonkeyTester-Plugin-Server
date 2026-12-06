/*
 * mt_rules.c — MT control rule language (proto 2), server flavour. See mt_rules.h and
 * docs/mt-control.md. Pure C (host unit-tested, test/host/run.sh).
 */

#include "mt_rules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_ws(char c) { return c == ' ' || c == '\t'; }

static const char *skip_ws(const char *p)
{
    while (is_ws(*p)) {
        p++;
    }
    return p;
}

/* Copy the next whitespace-delimited token into tok (cap bytes). Returns
 * its length (0 at end of line), or cap if it did not fit; *pp advances
 * past it. */
static size_t next_tok(const char **pp, char *tok, size_t cap)
{
    const char *p = skip_ws(*pp);
    size_t n = 0;
    while (p[n] != '\0' && !is_ws(p[n])) {
        n++;
    }
    *pp = p + n;
    if (n >= cap) {
        tok[0] = '\0';
        return cap;
    }
    memcpy(tok, p, n);
    tok[n] = '\0';
    return n;
}

/* Strict decimal integer in [lo, hi]. */
static bool parse_int(const char *s, long lo, long hi, long *out)
{
    if (*s == '\0') {
        return false;
    }
    long v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10 + (*p - '0');
        if (v > hi) {
            return false;
        }
    }
    if (v < lo) {
        return false;
    }
    *out = v;
    return true;
}

static bool parse_on_off(const char **pp, bool *on, const char **err)
{
    char tok[8];
    size_t n = next_tok(pp, tok, sizeof(tok));
    if (n == 0 || n >= sizeof(tok) ||
        (strcmp(tok, "on") != 0 && strcmp(tok, "off") != 0)) {
        *err = "expected on or off";
        return false;
    }
    if (*skip_ws(*pp) != '\0') {
        *err = "unexpected text after on/off";
        return false;
    }
    *on = strcmp(tok, "on") == 0;
    return true;
}

/* "<status> [<body>]" at *p. */
static bool parse_status_body(const char *p, mt_rule_t *r, const char **err)
{
    char tok[8];
    long v;
    size_t n = next_tok(&p, tok, sizeof(tok));
    if (n == 0) {
        *err = "missing status";
        return false;
    }
    if (n >= sizeof(tok) || !parse_int(tok, 100, 599, &v)) {
        *err = "bad status (100-599)";
        return false;
    }
    r->status = (int)v;
    p = skip_ws(p);
    size_t blen = strlen(p);
    if (blen > MT_RULE_BODY_MAX) {
        *err = "body too long (max 200 bytes)";
        return false;
    }
    memcpy(r->body, p, blen + 1);
    return true;
}

/* Strict decimal number: -?digits[.digits], in [lo, hi]. */
static bool parse_temp(const char *s, float lo, float hi, float *out)
{
    const char *p = s;
    if (*p == '-') {
        p++;
    }
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        p++, digits++;
    }
    if (digits == 0) {
        return false;
    }
    if (*p == '.') {
        p++;
        int frac = 0;
        while (*p >= '0' && *p <= '9') {
            p++, frac++;
        }
        if (frac == 0) {
            return false;
        }
    }
    if (*p != '\0') {
        return false;
    }
    float v = strtof(s, NULL);
    if (v < lo || v > hi) {
        return false;
    }
    *out = v;
    return true;
}

/* "<t1> [<t2> ...]" at p: 1..MT_SEQ_MAX temperatures into vals / *n. */
static bool parse_values(const char *p, float *vals, int *n_out, const char **err)
{
    char tok[16];
    size_t n;
    int cnt = 0;
    while ((n = next_tok(&p, tok, sizeof(tok))) != 0) {
        if (cnt >= MT_SEQ_MAX) {
            *err = "too many sequence values (max 8)";
            return false;
        }
        if (n >= sizeof(tok) ||
            !parse_temp(tok, MT_SEQ_MIN_C, MT_SEQ_MAX_C, &vals[cnt])) {
            *err = "bad sequence value (number, -55 to 125)";
            return false;
        }
        cnt++;
    }
    if (cnt == 0) {
        *err = "missing sequence values";
        return false;
    }
    *n_out = cnt;
    return true;
}

static bool parse_sequence(const char *p, mt_rule_t *r, const char **err)
{
    if (!parse_values(p, r->seq, &r->seq_n, err)) {
        return false;
    }
    r->action  = MT_ACT_SEQUENCE;
    r->status  = 200;
    r->seq_pos = 0;
    return true;
}

/* ─────────────────────────── mqtt directives ─────────────────────────── */

static bool is_hex_lower(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

bool mt_mqtt_topic_valid(const char *topic)
{
    if (strcmp(topic, "mt/system/time") == 0 || strcmp(topic, "mt/system/info") == 0) {
        return true;
    }
    static const char dev[] = "mt/device/";
    if (strncmp(topic, dev, sizeof(dev) - 1) != 0) {
        return false;
    }
    const char *m = topic + sizeof(dev) - 1;
    if (strlen(m) != 17) {
        return false;
    }
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2 ? m[i] != ':' : !is_hex_lower(m[i])) {
            return false;
        }
    }
    return true;
}

/* "<on|off>" alone at *pp, with the "expected ..." message for anything else. */
static bool parse_on_off_only(const char **pp, bool *on, const char *expected,
                              const char **err)
{
    char tok[8];
    size_t n = next_tok(pp, tok, sizeof(tok));
    if (n == 0 || n >= sizeof(tok) ||
        (strcmp(tok, "on") != 0 && strcmp(tok, "off") != 0) ||
        *skip_ws(*pp) != '\0') {
        *err = expected;
        return false;
    }
    *on = strcmp(tok, "on") == 0;
    return true;
}

/* Error messages that name a word of the line (like fake_hub.py's, which
 * quote it with Python's repr). The parser runs on one task (mt_control)
 * and in the host tests, so one static buffer is enough. */
static char s_err[200];

static const char *err_unknown_mqtt(const char *word)
{
    snprintf(s_err, sizeof(s_err),
             "unknown mqtt directive '%.24s' (on, off, publish, payload or sequence)", word);
    return s_err;
}

/* The words after "mqtt". Grammar and messages mirror fake_hub.py
 * (_mqtt_directive, _relative_topic) so a test line behaves the same on
 * the fake server and on a board. */
static bool parse_mqtt(const char *p, mt_mqtt_line_t *m, const char **err)
{
    char tok[MT_TOPIC_MAX];
    size_t n = next_tok(&p, tok, sizeof(tok));
    if (n == 0) {
        *err = "expected mqtt on|off, publish, payload or sequence";
        return false;
    }
    if (strcmp(tok, "on") == 0 || strcmp(tok, "off") == 0) {
        if (*skip_ws(p) != '\0') {
            *err = err_unknown_mqtt(tok); /* `mqtt on <more>`: as the fake */
            return false;
        }
        m->op = MT_MQTT_ON;
        m->on = strcmp(tok, "on") == 0;
        return true;
    }
    if (strcmp(tok, "publish") == 0) {
        m->op = MT_MQTT_PUBLISH;
        return parse_on_off_only(&p, &m->on, "expected mqtt publish on|off", err);
    }
    if (strcmp(tok, "sequence") == 0) {
        const char *rest = p;
        n = next_tok(&p, tok, sizeof(tok));
        if (n > 0 && n < sizeof(tok) && strcmp(tok, "normal") == 0 &&
            *skip_ws(p) == '\0') {
            m->op = MT_MQTT_SEQUENCE_NORMAL;
            return true;
        }
        m->op = MT_MQTT_SEQUENCE;
        return parse_values(rest, m->seq, &m->seq_n, err);
    }
    if (strcmp(tok, "payload") == 0) {
        n = next_tok(&p, tok, sizeof(tok));
        const char *body = skip_ws(p);
        size_t blen = strlen(body);
        while (blen > 0 && is_ws(body[blen - 1])) {
            blen--;
        }
        if (n == 0 || blen == 0) {
            *err = "expected mqtt payload <topic> <body>|empty|normal";
            return false;
        }
        if (n >= sizeof(tok)) {
            *err = "topic too long (max 63)";
            return false;
        }
        if (!mt_mqtt_topic_valid(tok)) {
            snprintf(s_err, sizeof(s_err),
                     "bad topic '%s': write the whole topic, mt/system/time, "
                     "mt/system/info or mt/device/<mac> (mac lower case with colons)", tok);
            *err = s_err;
            return false;
        }
        memcpy(m->topic, tok, n + 1);
        if (blen == 6 && strncmp(body, "normal", 6) == 0) {
            m->op = MT_MQTT_PAYLOAD_NORMAL;
            return true;
        }
        m->op = MT_MQTT_PAYLOAD;
        if (blen == 5 && strncmp(body, "empty", 5) == 0) {
            m->body[0] = '\0';
            return true;
        }
        if (blen > MT_RULE_BODY_MAX) {
            *err = "payload too long (max 200 bytes)";
            return false;
        }
        memcpy(m->body, body, blen);
        m->body[blen] = '\0';
        return true;
    }
    *err = err_unknown_mqtt(tok);
    return false;
}

bool mt_rule_parse(const char *line, mt_line_t *out, const char **err)
{
    static const char *dummy;
    if (err == NULL) {
        err = &dummy;
    }
    memset(out, 0, sizeof(*out));
    const char *p = line;
    char tok[MT_RULE_PATH_MAX];

    size_t n = next_tok(&p, tok, sizeof(tok));
    if (n == 0) {
        *err = "empty rule";
        return false;
    }
    if (strcmp(tok, "wifi") == 0) {
        out->kind = MT_LINE_WIFI;
        return parse_on_off(&p, &out->on, err);
    }
    if (strcmp(tok, "mqtt") == 0) {
        out->kind = MT_LINE_MQTT;
        return parse_mqtt(p, &out->mqtt, err);
    }

    mt_rule_t *r = &out->rule;
    out->kind = MT_LINE_RULE;
    if (strcmp(tok, "GET") == 0) {
        r->method = MT_M_GET;
    } else if (strcmp(tok, "POST") == 0) {
        r->method = MT_M_POST;
    } else if (strcmp(tok, "DELETE") == 0) {
        r->method = MT_M_DELETE;
    } else if (strcmp(tok, "ANY") == 0) {
        r->method = MT_M_ANY;
    } else {
        *err = "expected GET, POST, DELETE, ANY, wifi or mqtt";
        return false;
    }

    n = next_tok(&p, tok, sizeof(tok));
    if (n == 0) {
        *err = "missing path";
        return false;
    }
    if (n >= sizeof(tok)) {
        *err = "path too long (max 63)";
        return false;
    }
    if (tok[0] != '/' || strchr(tok, '?') != NULL) {
        *err = "bad path (must start with /, no query)";
        return false;
    }
    memcpy(r->path, tok, n + 1);

    n = next_tok(&p, tok, sizeof(tok));
    if (n == 0 || strcmp(tok, "->") != 0) {
        *err = "expected ->";
        return false;
    }

    const char *act = p;
    n = next_tok(&p, tok, sizeof(tok));
    if (n == 0) {
        *err = "missing response";
        return false;
    }
    if (strcmp(tok, "hang") == 0) {
        if (*skip_ws(p) != '\0') {
            *err = "unexpected text after hang";
            return false;
        }
        r->action = MT_ACT_HANG;
        return true;
    }
    if (strcmp(tok, "normal") == 0) {
        if (*skip_ws(p) != '\0') {
            *err = "unexpected text after normal";
            return false;
        }
        r->action = MT_ACT_NORMAL;
        return true;
    }
    if (strcmp(tok, "sequence") == 0) {
        return parse_sequence(p, r, err);
    }
    if (strcmp(tok, "delay") == 0) {
        long ms;
        n = next_tok(&p, tok, sizeof(tok));
        if (n == 0 || n >= sizeof(tok) ||
            !parse_int(tok, 0, MT_DELAY_MAX_MS, &ms)) {
            *err = "bad delay (0-60000 ms)";
            return false;
        }
        r->action   = MT_ACT_DELAY;
        r->delay_ms = (uint32_t)ms;
        return parse_status_body(p, r, err);
    }
    r->action = MT_ACT_RESPOND;
    return parse_status_body(act, r, err);
}

bool mt_rules_add(mt_rules_t *t, const mt_rule_t *rule, const char **err)
{
    for (int i = 0; i < t->n; i++) {
        if (t->r[i].method == rule->method &&
            strcmp(t->r[i].path, rule->path) == 0) {
            t->r[i] = *rule;
            return true;
        }
    }
    if (mt_rules_count(t) >= MT_RULES_MAX) {
        if (err) {
            *err = "too many rules (max 16)";
        }
        return false;
    }
    t->r[t->n++] = *rule;
    return true;
}

int mt_rules_count(const mt_rules_t *t)
{
    return t->n + t->mp_n + (t->mseq_on ? 1 : 0);
}

bool mt_mqtt_payload_set(mt_rules_t *t, const char *topic, const char *body,
                         const char **err)
{
    if (strlen(topic) >= MT_TOPIC_MAX || strlen(body) > MT_RULE_BODY_MAX) {
        if (err) {
            *err = "payload too long (max 200 bytes)";
        }
        return false;
    }
    for (int i = 0; i < t->mp_n; i++) {
        if (strcmp(t->mp[i].topic, topic) == 0) {
            strcpy(t->mp[i].body, body);
            return true;
        }
    }
    if (mt_rules_count(t) >= MT_RULES_MAX) {
        if (err) {
            *err = "too many rules (max 16)";
        }
        return false;
    }
    strcpy(t->mp[t->mp_n].topic, topic);
    strcpy(t->mp[t->mp_n].body, body);
    t->mp_n++;
    return true;
}

bool mt_mqtt_payload_remove(mt_rules_t *t, const char *topic)
{
    for (int i = 0; i < t->mp_n; i++) {
        if (strcmp(t->mp[i].topic, topic) == 0) {
            for (int j = i + 1; j < t->mp_n; j++) {
                t->mp[j - 1] = t->mp[j];
            }
            t->mp_n--;
            return true;
        }
    }
    return false;
}

const mt_mqtt_payload_t *mt_mqtt_payload_find(const mt_rules_t *t,
                                              const char *topic)
{
    for (int i = 0; i < t->mp_n; i++) {
        if (strcmp(t->mp[i].topic, topic) == 0) {
            return &t->mp[i];
        }
    }
    return NULL;
}

bool mt_mqtt_sequence_set(mt_rules_t *t, const float *vals, int n,
                          const char **err)
{
    if (n < 1 || n > MT_SEQ_MAX) {
        if (err) {
            *err = "missing sequence values";
        }
        return false;
    }
    if (!t->mseq_on && mt_rules_count(t) >= MT_RULES_MAX) {
        if (err) {
            *err = "too many rules (max 16)";
        }
        return false;
    }
    memcpy(t->mseq, vals, (size_t)n * sizeof(float));
    t->mseq_n = n;
    t->mseq_pos = 0;
    t->mseq_on = true;
    return true;
}

bool mt_mqtt_sequence_clear(mt_rules_t *t)
{
    bool was = t->mseq_on;
    t->mseq_on = false;
    t->mseq_n = 0;
    t->mseq_pos = 0;
    return was;
}

bool mt_mqtt_sequence_next(mt_rules_t *t, float *out)
{
    if (!t->mseq_on || t->mseq_n <= 0) {
        return false;
    }
    *out = t->mseq[t->mseq_pos];
    t->mseq_pos = (t->mseq_pos + 1) % t->mseq_n;
    return true;
}

bool mt_rules_remove(mt_rules_t *t, mt_method_t method, const char *path)
{
    for (int i = 0; i < t->n; i++) {
        if (t->r[i].method == method && strcmp(t->r[i].path, path) == 0) {
            for (int j = i + 1; j < t->n; j++) {
                t->r[j - 1] = t->r[j];
            }
            t->n--;
            return true;
        }
    }
    return false;
}

void mt_rules_clear(mt_rules_t *t)
{
    t->n = 0;
    t->mp_n = 0;
    mt_mqtt_sequence_clear(t);
}

const mt_rule_t *mt_rules_find(const mt_rules_t *t, mt_method_t method,
                               const char *uri)
{
    size_t len = strcspn(uri, "?");
    const mt_rule_t *any = NULL;
    for (int i = 0; i < t->n; i++) {
        const mt_rule_t *r = &t->r[i];
        if (strlen(r->path) != len || strncmp(r->path, uri, len) != 0) {
            continue;
        }
        if (r->method == method) {
            return r;
        }
        if (r->method == MT_M_ANY) {
            any = r;
        }
    }
    return any;
}

bool mt_rules_take(mt_rules_t *t, mt_method_t method, const char *uri,
                   mt_rule_t *out)
{
    mt_rule_t *r = (mt_rule_t *)mt_rules_find(t, method, uri);
    if (r == NULL) {
        return false;
    }
    *out = *r;
    if (r->action == MT_ACT_SEQUENCE && r->seq_n > 0) {
        r->seq_pos = (r->seq_pos + 1) % r->seq_n;
    }
    return true;
}

size_t mt_body_expand(const char *body, const mt_vars_t *v,
                      char *out, size_t cap)
{
    if (cap == 0) {
        return 0;
    }
    size_t o = 0;
    char num[24];
    for (const char *p = body; *p && o + 1 < cap;) {
        const char *val = NULL;
        size_t skip = 0;
        if (*p == '{') {
            if (strncmp(p, "{device}", 8) == 0) {
                val = v->device, skip = 8;
            } else if (strncmp(p, "{mac}", 5) == 0) {
                val = v->mac, skip = 5;
            } else if (strncmp(p, "{ip}", 4) == 0) {
                val = v->ip, skip = 4;
            } else if (strncmp(p, "{ts_ms}", 7) == 0) {
                snprintf(num, sizeof(num), "%lld", v->ts_ms);
                val = num, skip = 7;
            }
        }
        if (skip == 0) {
            out[o++] = *p++;
            continue;
        }
        p += skip;
        for (const char *s = val ? val : ""; *s && o + 1 < cap; s++) {
            out[o++] = *s;
        }
    }
    out[o] = '\0';
    return o;
}

bool mt_mqtt_select(bool publish_on, const char *override,
                    const char *real, size_t real_len, const mt_vars_t *vars,
                    char *buf, size_t cap, const char **out, size_t *out_len)
{
    if (!publish_on) {
        return false;
    }
    if (override != NULL) {
        *out_len = mt_body_expand(override, vars, buf, cap);
        *out = buf;
        return true;
    }
    *out = real != NULL ? real : "";
    *out_len = real != NULL ? real_len : 0;
    return true;
}

const char *mt_body_content_type(const char *body)
{
    return (body[0] == '{' || body[0] == '[') ? "application/json"
                                               : "text/plain";
}

const char *mt_status_line(int status, char *buf, size_t cap)
{
    static const struct { int code; const char *text; } k[] = {
        {200, "OK"}, {201, "Created"}, {202, "Accepted"},
        {204, "No Content"}, {301, "Moved Permanently"}, {302, "Found"},
        {304, "Not Modified"}, {400, "Bad Request"}, {401, "Unauthorized"},
        {403, "Forbidden"}, {404, "Not Found"}, {405, "Method Not Allowed"},
        {408, "Request Timeout"}, {409, "Conflict"}, {413, "Payload Too Large"},
        {429, "Too Many Requests"}, {500, "Internal Server Error"},
        {501, "Not Implemented"}, {502, "Bad Gateway"},
        {507, "Insufficient Storage"},
        {503, "Service Unavailable"}, {504, "Gateway Timeout"},
    };
    const char *text = "Status";
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (k[i].code == status) {
            text = k[i].text;
            break;
        }
    }
    snprintf(buf, cap, "%d %s", status, text);
    return buf;
}
