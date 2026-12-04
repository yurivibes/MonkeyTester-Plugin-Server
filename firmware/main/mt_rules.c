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

/* "<t1> [<t2> ...]" at p: 1..MT_SEQ_MAX temperatures. */
static bool parse_sequence(const char *p, mt_rule_t *r, const char **err)
{
    char tok[16];
    size_t n;
    r->seq_n = 0;
    while ((n = next_tok(&p, tok, sizeof(tok))) != 0) {
        if (r->seq_n >= MT_SEQ_MAX) {
            *err = "too many sequence values (max 8)";
            return false;
        }
        if (n >= sizeof(tok) ||
            !parse_temp(tok, MT_SEQ_MIN_C, MT_SEQ_MAX_C, &r->seq[r->seq_n])) {
            *err = "bad sequence value (number, -55 to 125)";
            return false;
        }
        r->seq_n++;
    }
    if (r->seq_n == 0) {
        *err = "missing sequence values";
        return false;
    }
    r->action  = MT_ACT_SEQUENCE;
    r->status  = 200;
    r->seq_pos = 0;
    return true;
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
        *err = "expected GET, POST, DELETE, ANY or wifi";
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
    if (t->n >= MT_RULES_MAX) {
        if (err) {
            *err = "too many rules (max 16)";
        }
        return false;
    }
    t->r[t->n++] = *rule;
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
