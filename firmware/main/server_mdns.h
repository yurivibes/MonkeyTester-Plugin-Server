/*
 * server_mdns.h — advertise the server as _tsserver._tcp (docs/server-protocol.md 1).
 */
#ifndef SERVER_MDNS_H_
#define SERVER_MDNS_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start mDNS: hostname + instance tsserver-<mac6>, service _tsserver._tcp on
 * port, TXT proto/mac/fw. Call after server_set_identity and wifi_start. */
void server_mdns_start(uint16_t port);

#ifdef __cplusplus
}
#endif

#endif /* SERVER_MDNS_H_ */
