/*
 * mt_rules.h — MT control rule language (proto 2): parser, rule table,
 * body placeholders. Pure C, no ESP-IDF dependencies, so it is unit-tested
 * on the host (test/host/test_mt_rules.c). Grammar: docs/mt-control.md,
 * "Rule language". Adapted from the Esp32-Sensor firmware; the server
 * adds DELETE and its own `mqtt` directives for the embedded broker
 * (docs/mt-control.md "MQTT", docs/server-protocol.md 4a).
 *
 *   <METHOD> <path> -> <status> [<body>]       METHOD: GET POST DELETE ANY
 *   <METHOD> <path> -> hang
 *   <METHOD> <path> -> delay <ms> <status> [<body>]
 *   <METHOD> <path> -> sequence <t1> [<t2> ...]
 *                        (the server's normal JSON for the path, every
 *                         temperature_c = the next value, one per request)
 *   <METHOD> <path> -> normal      (drop that rule)
 *   wifi on|off
 *   mqtt on|off
 *   mqtt publish on|off
 *   mqtt payload <topic> <body>|empty|normal
 *                        (<topic>: mt/system/time, mt/system/info or
 *                         mt/device/<mac>, the whole topic)
 *   mqtt sequence <t1> [<t2> ...] | normal
 *
 * HTTP rules, MQTT payload overrides and the MQTT sequence share the
 * MT_RULES_MAX budget. The table is not locked here; mt_control.c
 * serialises access.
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
#define MT_TOPIC_MAX      64    /* MQTT topic in a directive, incl. NUL */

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

typedef enum { MT_LINE_RULE = 0, MT_LINE_WIFI, MT_LINE_MQTT } mt_line_kind_t;

typedef enum {
    MT_MQTT_ON = 0,          /* mqtt on|off            (on) */
    MT_MQTT_PUBLISH,         /* mqtt publish on|off    (on) */
    MT_MQTT_PAYLOAD,         /* mqtt payload <topic> <body>|empty (topic, body) */
    MT_MQTT_PAYLOAD_NORMAL,  /* mqtt payload <topic> normal       (topic) */
    MT_MQTT_SEQUENCE,        /* mqtt sequence <t1> ...  (seq, seq_n) */
    MT_MQTT_SEQUENCE_NORMAL, /* mqtt sequence normal */
} mt_mqtt_op_t;

/* A parsed `mqtt` directive. body "" = `empty` (a zero-byte payload). */
typedef struct {
    mt_mqtt_op_t op;
    bool         on;
    char         topic[MT_TOPIC_MAX];
    char         body[MT_RULE_BODY_MAX + 1];
    float        seq[MT_SEQ_MAX];
    int          seq_n;
} mt_mqtt_line_t;

typedef struct {
    mt_line_kind_t kind;
    bool           on;   /* MT_LINE_WIFI */
    mt_rule_t      rule; /* MT_LINE_RULE */
    mt_mqtt_line_t mqtt; /* MT_LINE_MQTT */
} mt_line_t;

/* An MQTT payload override: topic's retained payload is body (with the
 * placeholders expanded) instead of the real one; "" = zero bytes. */
typedef struct {
    char topic[MT_TOPIC_MAX];
    char body[MT_RULE_BODY_MAX + 1];
} mt_mqtt_payload_t;

typedef struct {
    mt_rule_t r[MT_RULES_MAX];
    int       n;
    /* MQTT directives that count as rules */
    mt_mqtt_payload_t mp[MT_RULES_MAX];
    int       mp_n;
    bool      mseq_on;
    float     mseq[MT_SEQ_MAX];
    int       mseq_n;
    int       mseq_pos;   /* index the next published reading gets */
} mt_rules_t;

/* Parse one rule line. Returns true on success; on failure *err points to
 * a static message ("expected ->", "bad status", ...). */
bool mt_rule_parse(const char *line, mt_line_t *out, const char **err);

/* Add a response rule; one with the same method and path is replaced.
 * Returns false (err "too many rules (max 16)") when the budget (shared
 * with the MQTT overrides) is used up. */
bool mt_rules_add(mt_rules_t *t, const mt_rule_t *rule, const char **err);

/* Remove the rule with exactly this method and path. Returns whether one
 * was removed (removing a rule that isn't there is not an error). */
bool mt_rules_remove(mt_rules_t *t, mt_method_t method, const char *path);

/* Drop every HTTP rule and MQTT override / sequence. */
void mt_rules_clear(mt_rules_t *t);

/* HTTP rules + MQTT payload overrides + (1 if an MQTT sequence is set):
 * the `rules` count of the protocol, at most MT_RULES_MAX. */
int mt_rules_count(const mt_rules_t *t);

/* Is topic one a `mqtt payload` directive may name: mt/system/time,
 * mt/system/info or mt/device/<mac> (lower case with colons)? */
bool mt_mqtt_topic_valid(const char *topic);

/* Set (or replace) the payload override for topic. False (err "too many
 * rules (max 16)") when the budget is used up. */
bool mt_mqtt_payload_set(mt_rules_t *t, const char *topic, const char *body,
                         const char **err);
/* Remove topic's override; whether there was one. */
bool mt_mqtt_payload_remove(mt_rules_t *t, const char *topic);
/* topic's override, or NULL. */
const mt_mqtt_payload_t *mt_mqtt_payload_find(const mt_rules_t *t,
                                              const char *topic);

/* Set the MQTT sequence (starts again at the first value). False (err
 * "too many rules (max 16)") when no budget is left for it. */
bool mt_mqtt_sequence_set(mt_rules_t *t, const float *vals, int n,
                          const char **err);
/* Drop the sequence; whether one was set. */
bool mt_mqtt_sequence_clear(mt_rules_t *t);
/* The value for the next published reading (moves on, wrapping); false
 * when no sequence is set. */
bool mt_mqtt_sequence_next(mt_rules_t *t, float *out);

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

/* What the server publishes on an MQTT topic now (fake_hub.py _republish):
 * false = nothing (`mqtt publish off`). Otherwise *out / *out_len is the
 * payload: the topic's `mqtt payload` override (override != NULL; ""
 * = `empty`, a zero-byte payload) with {device} {mac} {ip} {ts_ms}
 * expanded into buf (capacity cap), else the real payload. */
bool mt_mqtt_select(bool publish_on, const char *override,
                    const char *real, size_t real_len, const mt_vars_t *vars,
                    char *buf, size_t cap, const char **out, size_t *out_len);

/* "application/json" if body starts with '{' or '[', else "text/plain". */
const char *mt_body_content_type(const char *body);

/* Status line text for httpd_resp_set_status, e.g. "503 Service
 * Unavailable"; buf must hold at least 40 bytes. Returns buf. */
const char *mt_status_line(int status, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MT_RULES_H_ */
