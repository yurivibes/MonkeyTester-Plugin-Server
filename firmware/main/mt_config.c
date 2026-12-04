/*
 * mt_config.c — run-time network settings: key names, value checks and the
 * `config get` JSON (see mt_config.h). Pure C, host unit-tested.
 */

#include "mt_config.h"

#include <stdio.h>
#include <string.h>

static const char *const s_names[MT_CFG_COUNT] = {
    [MT_CFG_WIFI_SSID]     = "wifi_ssid",
    [MT_CFG_WIFI_PASSWORD] = "wifi_password",
    [MT_CFG_IP]            = "ip",
    [MT_CFG_NETMASK]       = "netmask",
    [MT_CFG_GATEWAY]       = "gateway",
    [MT_CFG_DNS]           = "dns",
};

const char *mt_cfg_key_name(mt_cfg_key_t key)
{
    return (unsigned)key < MT_CFG_COUNT ? s_names[key] : NULL;
}

int mt_cfg_key_find(const char *name)
{
    if (name == NULL) {
        return -1;
    }
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        if (strcmp(name, s_names[k]) == 0) {
            return k;
        }
    }
    return -1;
}

bool mt_cfg_parse_ip4(const char *s, unsigned char out[4])
{
    unsigned char b[4];
    if (s == NULL) {
        return false;
    }
    for (int part = 0; part < 4; part++) {
        if (part > 0) {
            if (*s != '.') {
                return false;
            }
            s++;
        }
        if (*s < '0' || *s > '9') {
            return false;
        }
        if (s[0] == '0' && s[1] >= '0' && s[1] <= '9') {
            return false; /* leading zero: octal in some parsers */
        }
        unsigned v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (unsigned)(*s - '0');
            if (++digits > 3 || v > 255) {
                return false;
            }
            s++;
        }
        b[part] = (unsigned char)v;
    }
    if (*s != '\0') {
        return false;
    }
    if (out != NULL) {
        memcpy(out, b, 4);
    }
    return true;
}

static bool netmask_ok(const char *s)
{
    unsigned char b[4];
    if (!mt_cfg_parse_ip4(s, b)) {
        return false;
    }
    unsigned long m = ((unsigned long)b[0] << 24) | ((unsigned long)b[1] << 16) |
                      ((unsigned long)b[2] << 8) | (unsigned long)b[3];
    if (m == 0) {
        return false;
    }
    /* Contiguous ones from the top: ~m + 1 is a power of two (or 2^32). */
    unsigned long inv = (~m) & 0xFFFFFFFFUL;
    return (inv & (inv + 1)) == 0;
}

bool mt_cfg_validate(mt_cfg_key_t key, const char *value, const char **err)
{
    const char *e = NULL;
    size_t n = value ? strlen(value) : 0;
    if (value == NULL) {
        value = "";
    }
    switch (key) {
    case MT_CFG_WIFI_SSID:
        if (n > MT_CFG_SSID_MAX) {
            e = "ssid too long";
        }
        break;
    case MT_CFG_WIFI_PASSWORD:
        if (n > MT_CFG_PASSWORD_MAX) {
            e = "password too long";
        } else if (n > 0 && n < MT_CFG_PASSWORD_MIN) {
            e = "password too short";
        }
        break;
    case MT_CFG_IP:
        if (strcmp(value, MT_CFG_DHCP) != 0 && !mt_cfg_parse_ip4(value, NULL)) {
            e = "bad ip";
        }
        break;
    case MT_CFG_NETMASK:
        if (!netmask_ok(value)) {
            e = "bad netmask";
        }
        break;
    case MT_CFG_GATEWAY:
        if (!mt_cfg_parse_ip4(value, NULL)) {
            e = "bad gateway";
        }
        break;
    case MT_CFG_DNS:
        if (n > 0 && !mt_cfg_parse_ip4(value, NULL)) {
            e = "bad dns";
        }
        break;
    default:
        e = "unknown key";
        break;
    }
    if (e != NULL) {
        if (err != NULL) {
            *err = e;
        }
        return false;
    }
    return true;
}

bool mt_cfg_split_set(char *args, char **key, char **value)
{
    char *p = args;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == '\0') {
        return false;
    }
    *key = p;
    while (*p && *p != ' ' && *p != '\t') {
        p++;
    }
    if (*p) {
        *p++ = '\0'; /* exactly one separator: the rest is the value */
    }
    *value = p;
    return true;
}

/* ── JSON ── */

typedef struct {
    char  *buf;
    size_t cap;
    size_t n;
    bool   over;
} jb_t;

static void jb_raw(jb_t *w, const char *s)
{
    size_t len = strlen(s);
    if (w->over || w->n + len + 1 > w->cap) {
        w->over = true;
        return;
    }
    memcpy(w->buf + w->n, s, len + 1);
    w->n += len;
}

static void jb_str(jb_t *w, const char *s)
{
    jb_raw(w, "\"");
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        char tmp[8];
        if (*p == '"') {
            jb_raw(w, "\\\"");
        } else if (*p == '\\') {
            jb_raw(w, "\\\\");
        } else if (*p < 0x20 || *p == 0x7f) {
            snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
            jb_raw(w, tmp);
        } else {
            tmp[0] = (char)*p;
            tmp[1] = '\0';
            jb_raw(w, tmp);
        }
    }
    jb_raw(w, "\"");
}

static size_t jb_done(jb_t *w)
{
    if (w->over) {
        if (w->cap) {
            w->buf[0] = '\0';
        }
        return 0;
    }
    return w->n;
}

static void jb_keys(jb_t *w, unsigned mask)
{
    bool first = true;
    jb_raw(w, "[");
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        if (mask & (1u << k)) {
            if (!first) {
                jb_raw(w, ",");
            }
            first = false;
            jb_str(w, s_names[k]);
        }
    }
    jb_raw(w, "]");
}

static void jb_values(jb_t *w, const mt_cfg_values_t *v)
{
    bool first = true;
    jb_raw(w, "{");
    for (int k = 0; k < MT_CFG_COUNT; k++) {
        if (k == MT_CFG_WIFI_PASSWORD) {
            continue; /* write-only */
        }
        if (!first) {
            jb_raw(w, ",");
        }
        first = false;
        jb_str(w, s_names[k]);
        jb_raw(w, ":");
        jb_str(w, v->v[k]);
    }
    jb_raw(w, "}");
}

size_t mt_cfg_keys_json(unsigned mask, char *out, size_t cap)
{
    jb_t w = { out, cap, 0, cap == 0 };
    if (cap) {
        out[0] = '\0';
    }
    jb_keys(&w, mask);
    return jb_done(&w);
}

size_t mt_cfg_get_json(const mt_cfg_values_t *eff, const mt_cfg_values_t *build,
                       unsigned board_mask, bool pending_reboot,
                       char *out, size_t cap)
{
    jb_t w = { out, cap, 0, cap == 0 };
    if (cap) {
        out[0] = '\0';
    }
    const char *pw = eff->v[MT_CFG_WIFI_PASSWORD];
    jb_raw(&w, "{\"config\":");
    jb_values(&w, eff);
    jb_raw(&w, ",\"build\":");
    jb_values(&w, build);
    jb_raw(&w, ",\"board\":");
    jb_keys(&w, board_mask);
    jb_raw(&w, ",\"password_set\":");
    jb_raw(&w, (pw != NULL && pw[0] != '\0') ? "true" : "false");
    jb_raw(&w, ",\"pending_reboot\":");
    jb_raw(&w, pending_reboot ? "true" : "false");
    jb_raw(&w, "}");
    return jb_done(&w);
}
