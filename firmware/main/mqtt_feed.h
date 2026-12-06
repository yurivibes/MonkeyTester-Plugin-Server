/*
 * mqtt_feed.h — the live feed (docs/server-protocol.md section 4a): what the
 * server publishes on its own broker (mqtt_broker.c), and when.
 *
 *   mt/system/info     the GET /info.json object: at start and whenever it
 *                      changes (sensors, ip, time_synced)
 *   mt/system/time     {"time":"10:22PM"} every second on the second
 *                      boundary once SNTP has synced; nothing before
 *   mt/device/<mac>    one GET /devices/<mac> entry: every stored report,
 *                      when `online` turns false, at start; empty (clears
 *                      the retained message) when the sensor is forgotten
 *                      or evicted
 *
 * Everything is retained, QoS 0. Every publish goes through the MT `mqtt`
 * directives (mt_control.c): `publish off` suppresses it, a `payload`
 * override replaces it, a `sequence` replaces temperature_c.
 *
 * Test builds only (CONFIG_MT_CONTROL): release builds have no broker and
 * every call below is a no-op.
 */
#ifndef MQTT_FEED_H_
#define MQTT_FEED_H_

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MQTT_TOPIC_INFO   "mt/system/info"
#define MQTT_TOPIC_TIME   "mt/system/time"
#define MQTT_TOPIC_DEVICE "mt/device/"   /* + <mac> */

#if !defined(ESP_PLATFORM) || CONFIG_MT_CONTROL

/* Start the broker (CONFIG_SERVER_MQTT_PORT) and the 1 Hz ticker, and
 * publish the current state. Call from app_main after server_init() and
 * server_time_start(), before mDNS (the TXT record carries the port). */
void mqtt_feed_start(void);

/* A sensor's registry entry changed (stored report) or went away
 * (forgotten, evicted, factory reset): republish its topic (empty when it
 * is gone) and mt/system/info if that changed. Safe before start. */
void mqtt_feed_device_changed(const char *mac);

/* MT directives (mt_control.c). */
void mqtt_feed_republish(const char *topic); /* topic's override changed */
void mqtt_feed_republish_devices(void);      /* `mqtt sequence normal` */
void mqtt_feed_publish_all(void);            /* `mqtt publish on`, `clear` after a pause */

#else /* release build: no live feed */

static inline void mqtt_feed_start(void) {}
static inline void mqtt_feed_device_changed(const char *mac) { (void)mac; }

#endif

#ifdef __cplusplus
}
#endif

#endif /* MQTT_FEED_H_ */
