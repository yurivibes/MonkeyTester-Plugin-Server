/*
 * mt_rules.h — MT control rule language (proto 2): parser, rule table,
 * body placeholders. Pure C, no ESP-IDF dependencies, so it is unit-tested
 * on the host (test/host/test_mt_rules.c). Grammar: docs/mt-control.md,
 * "Rule language". Adapted from the Esp32-Sensor firmware; the server
 * adds DELETE and has no MQTT directive.
 *
 *   <METHOD> <path> -> <status> [<body>]       METHOD: GET POST DELETE ANY
 *   <METHOD> <path> -> hang
 *   <METHOD> <path> -> delay <ms> <status> [<body>]
 *   <METHOD> <path> -> sequence <t1> [<t2> ...]
 *                        (the server's normal JSON for the path, every
 *                         temperature_c = the next value, one per request)
 *   <METHOD> <path> -> normal      (drop that rule)
 *   wifi on|off
 *
 * The table is not locked here; mt_control.c serialises access.
 */
#ifndef MT_RULES_H_
#define MT_RULES_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MT_RULES_MAX      16
#define MT_RULE_PATH_MAX  64    /* incl. NUL */
#define MT_RULE_BODY_MAX  200   /* bytes, excl. NUL */
#define MT_DELAY_MAX_MS   60000
#define MT_HANG_MAX_S     120
#define MT_SEQ_MAX        8     /* values in one `sequence` rule */
#define MT_SEQ_MIN_C      (-55) /* DS18B20 range, degrees Celsius */
#define MT_SEQ_MAX_C      125

typedef enum { MT_M_GET = 0, MT_M_POST, MT_M_DELETE, MT_M_ANY } mt_method_t;

typedef enum {
    MT_ACT_RESPOND = 0, /* answer status + body now */
    MT_ACT_HANG,        /* never answer (until cleared / MT_HANG_MAX_S) */
    MT_ACT_DELAY,       /* wait delay_ms, then answer status + body */
    MT_ACT_NORMAL,      /* parse result only: remove the rule for method+path */
    MT_ACT_SEQUENCE,    /* normal JSON, every temperature_c = next value */
} mt_action_t;

typedef struct {
    mt_method_t method;
    mt_action_t action;
    int         status;
    uint32_t    delay_ms;
    char        path[MT_RULE_PATH_MAX];
    char        body[MT_RULE_BODY_MAX + 1];
    /* MT_ACT_SEQUENCE: the values, how many, and the index the next
     * request gets (in the table) or this request got (in a copy from
     * mt_rules_take). */
    float       seq[MT_SEQ_MAX];
    int         seq_n;
    int         seq_pos;
} mt_rule_t;

typedef enum { MT_LINE_RULE = 0, MT_LINE_WIFI } mt_line_kind_t;

typedef struct {
    mt_line_kind_t kind;
    bool           on;   /* MT_LINE_WIFI */
    mt_rule_t      rule; /* MT_LINE_RULE */
} mt_line_t;

typedef struct {
    mt_rule_t r[MT_RULES_MAX];
    int       n;
} mt_rules_t;

/* Parse one rule line. Returns true on success; on failure *err points to
 * a static message ("expected ->", "bad status", ...). */
bool mt_rule_parse(const char *line, mt_line_t *out, const char **err);

/* Add a response rule; one with the same method and path is replaced.
 * Returns false (err "too many rules") when the table is full. */
bool mt_rules_add(mt_rules_t *t, const mt_rule_t *rule, const char **err);

/* Remove the rule with exactly this method and path. Returns whether one
 * was removed (removing a rule that isn't there is not an error). */
bool mt_rules_remove(mt_rules_t *t, mt_method_t method, const char *path);

void mt_rules_clear(mt_rules_t *t);

/* Find the rule for a request. method is MT_M_GET, MT_M_POST or MT_M_DELETE; uri may
 * carry a query string (ignored). A rule for the exact method wins over
 * an ANY rule. Returns NULL when no rule matches. */
const mt_rule_t *mt_rules_find(const mt_rules_t *t, mt_method_t method,
                               const char *uri);

/* Like mt_rules_find, but copies the rule into *out and, for a
 * `sequence` rule, moves the table's position on to the next value
 * (wrapping after the last). out->seq_pos is the value for this request.
 * Returns false when no rule matches. */
bool mt_rules_take(mt_rules_t *t, mt_method_t method, const char *uri,
                   mt_rule_t *out);

/* Values substituted for {device} {mac} {ip} {ts_ms} in a body. */
typedef struct {
    const char *device;
    const char *mac;
    const char *ip;
    long long   ts_ms;
} mt_vars_t;

/* Expand placeholders in body into out (capacity cap, always
 * NUL-terminated, truncated if needed). Returns the length written. */
size_t mt_body_expand(const char *body, const mt_vars_t *v,
                      char *out, size_t cap);

/* "application/json" if body starts with '{' or '[', else "text/plain". */
const char *mt_body_content_type(const char *body);

/* Status line text for httpd_resp_set_status, e.g. "503 Service
 * Unavailable"; buf must hold at least 40 bytes. Returns buf. */
const char *mt_status_line(int status, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MT_RULES_H_ */
