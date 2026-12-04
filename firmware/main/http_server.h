/*
 * http_server.h — the server's HTTP API (docs/server-protocol.md sections 2, 4).
 */
#ifndef HTTP_SERVER_H_
#define HTTP_SERVER_H_

#ifdef __cplusplus
extern "C" {
#endif

/* Start the HTTP server (CONFIG_HTTP_PORT) and register:
 *   POST   /report
 *   GET    /info.json
 *   GET    /devices
 *   GET    /devices/<mac>
 *   GET    /devices/<mac>/history
 *   DELETE /devices/<mac>
 * In MT_CONTROL builds every route goes through the MT rule gate. */
void http_server_start(void);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_SERVER_H_ */
