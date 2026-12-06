/*
 * mqtt_broker.h — the server's embedded MQTT broker (docs/server-protocol.md
 * section 4a): MQTT 3.1.1 over plain TCP, QoS 0 only, retained messages,
 * at most CONFIG_SERVER_MQTT_MAX_CLIENTS clients, no authentication.
 *
 * The server is the only publisher (mqtt_broker_publish, called by
 * mqtt_feed.c); anything a client publishes is acknowledged as the
 * protocol requires and dropped. Behaviour and limits mirror the fake
 * server's broker (MonkeyTester-Esp32-Server/fake_mqtt.py):
 *
 *   - packets from a client are capped at 4 KiB (MQTT_MAX_PACKET); bigger
 *     ones close the connection
 *   - CONNECT within 10 s of the TCP connect, then keep-alive enforced at
 *     1.5 x the client's value (0 = none)
 *   - SUBSCRIBE with `+` / `#` filters (up to MQTT_BROKER_SUBS_MAX per
 *     client), every grant QoS 0; UNSUBSCRIBE; PINGREQ; DISCONNECT
 *   - retained: an empty retained publish clears the topic (and still goes
 *     to current subscribers); a new subscription gets the matching
 *     retained messages (retain flag set), live messages go out with the
 *     flag clear
 *   - a client that does not read (its send buffer, MQTT_BROKER_TX_BUF,
 *     fills up) is dropped, so it can never block the publisher
 *   - over the client cap, or while not accepting (`mqtt off`), CONNECT
 *     is answered with CONNACK 3 (server unavailable) and closed
 *
 * One FreeRTOS task owns every socket; the publish/control calls below are
 * thread-safe and only queue data and wake that task.
 */
#ifndef MQTT_BROKER_H_
#define MQTT_BROKER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MQTT_BROKER_TOPIC_MAX    64    /* retained topic, incl. NUL */
#define MQTT_BROKER_FILTER_MAX   64    /* subscription filter, incl. NUL */
#define MQTT_BROKER_SUBS_MAX     8     /* filters per client */
#define MQTT_BROKER_RETAINED_MAX 40    /* info + time + 16 sensors + overrides */
#define MQTT_BROKER_TX_BUF       6144  /* per-client send buffer */

/* The broker is compiled into test builds only (CONFIG_MT_CONTROL; the host
 * tests build it without ESP_PLATFORM). Release builds get the no-op
 * stubs below: no broker, mqtt_broker_port() == 0. */
#if !defined(ESP_PLATFORM) || CONFIG_MT_CONTROL

/* Listen on port (all interfaces) and start the broker task. */
esp_err_t mqtt_broker_start(uint16_t port, int max_clients);

/* The port while the broker runs, else 0. */
uint16_t mqtt_broker_port(void);

/* Publish retained, QoS 0. len 0 clears the retained message. */
void mqtt_broker_publish(const char *topic, const void *payload, size_t len);

/* `mqtt on|off`: off drops every client (no DISCONNECT, the socket just
 * closes) and refuses new ones until on. */
void mqtt_broker_set_accepting(bool on);

/* Close every client connection (e.g. `wifi off`); new ones are accepted. */
void mqtt_broker_drop_clients(void);

/* Clients connected (CONNECT accepted) now. */
int mqtt_broker_client_count(void);

/* Copy up to max retained topics into topics; returns how many. */
int mqtt_broker_retained_topics(char (*topics)[MQTT_BROKER_TOPIC_MAX], int max);

#else /* release build: no broker */

static inline uint16_t mqtt_broker_port(void) { return 0; }
static inline void mqtt_broker_set_accepting(bool on) { (void)on; }
static inline void mqtt_broker_drop_clients(void) {}
static inline int  mqtt_broker_client_count(void) { return 0; }

#endif

#ifdef __cplusplus
}
#endif

#endif /* MQTT_BROKER_H_ */
