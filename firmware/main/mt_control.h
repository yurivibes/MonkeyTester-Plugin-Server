/*
 * mt_control.h — serial test-control protocol (MT control, proto 4), server
 * flavour (role "server"; docs/mt-control.md).
 *
 * Test builds (CONFIG_MT_CONTROL=y) accept `@mt <id> <cmd> [args]` lines on
 * the console UART so a test harness (the MonkeyTester-Esp32 plugin) can
 * load HTTP response rules for the server's API, steer the MQTT live feed
 * (`mqtt` directives), turn the station off, forget sensors, factory-reset
 * the registry, or read the network settings (`config get`). Rules are RAM
 * only. Without CONFIG_MT_CONTROL the hooks below are static inline no-ops
 * (and there is no MQTT broker at all).
 */
#ifndef MT_CONTROL_H_
#define MT_CONTROL_H_

#include <stdbool.h>

#include "sdkconfig.h"
#include "mt_rules.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_MT_CONTROL

/* Start the console reader task and print `@mt - ready <status>`. Call
 * once from app_main after the HTTP server and Wi-Fi have been started. */
void mt_control_start(void);

/* Copy the response rule for this request into *out (a `sequence` rule
 * moves on to its next value: call once per request served). Returns
 * false when no rule matches (serve the request normally). */
bool mt_http_rule(mt_method_t method, const char *uri, mt_rule_t *out);

/* Directive `wifi off`: the station is down, do not (re)associate. */
bool mt_wifi_off(void);

/* MQTT directives, read by mqtt_feed.c. */
/* false while `mqtt publish off`. */
bool mt_mqtt_publish_on(void);
/* topic's `mqtt payload` override (unexpanded, "" = empty) into body
 * (MT_RULE_BODY_MAX + 1 bytes); false when there is none. */
bool mt_mqtt_override(const char *topic, char *body);
bool mt_mqtt_has_override(const char *topic);
/* The value for the next published reading under `mqtt sequence` (moves
 * it on); false when no sequence is set. */
bool mt_mqtt_sequence_take(float *v);
/* Topics with an override; returns how many (at most max). */
int  mt_mqtt_override_topics(char (*topics)[MT_TOPIC_MAX], int max);

#else /* !CONFIG_MT_CONTROL */

static inline void mt_control_start(void) {}
static inline bool mt_wifi_off(void) { return false; }
static inline bool mt_mqtt_publish_on(void) { return true; }
static inline bool mt_mqtt_override(const char *topic, char *body)
{
    (void)topic;
    (void)body;
    return false;
}
static inline bool mt_mqtt_has_override(const char *topic) { (void)topic; return false; }
static inline bool mt_mqtt_sequence_take(float *v) { (void)v; return false; }
static inline int  mt_mqtt_override_topics(char (*topics)[MT_TOPIC_MAX], int max)
{
    (void)topics;
    (void)max;
    return 0;
}

#endif /* CONFIG_MT_CONTROL */

#ifdef __cplusplus
}
#endif

#endif /* MT_CONTROL_H_ */