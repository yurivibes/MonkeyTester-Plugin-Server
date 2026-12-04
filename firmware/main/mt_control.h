/*
 * mt_control.h — serial test-control protocol (MT control, proto 3), server
 * flavour (role "server"; docs/mt-control.md).
 *
 * Test builds (CONFIG_MT_CONTROL=y) accept `@mt <id> <cmd> [args]` lines on
 * the console UART so a test harness (the MonkeyTester-Esp32 plugin) can
 * load HTTP response rules for the server's API, turn the station off, forget
 * sensors, factory-reset the registry, or change the network settings saved on
 * the board (`config get|set|reset`, NVS mtcfg). Rules are RAM only. Without
 * CONFIG_MT_CONTROL the hooks below are static inline no-ops.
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

#else /* !CONFIG_MT_CONTROL */

static inline void mt_control_start(void) {}
static inline bool mt_wifi_off(void) { return false; }

#endif /* CONFIG_MT_CONTROL */

#ifdef __cplusplus
}
#endif

#endif /* MT_CONTROL_H_ */