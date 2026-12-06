/*
 * mqtt_broker.c — the server's embedded MQTT 3.1.1 broker. See
 * mqtt_broker.h for what it does; mqtt_codec.c has the wire format.
 *
 * Threading: s_task owns every socket (accept, recv, send, close) and
 * waits in select(). Other tasks (mqtt_feed.c, mt_control.c) take s_lock,
 * change state — queue bytes into a client's tx buffer, mark a client to
 * be closed — and wake s_task through a loopback UDP socket pair.
 */

#include "mqtt_broker.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "mqtt_codec.h"

static const char *TAG = "mqtt";

#define RX_BUF             (MQTT_MAX_HEADER + MQTT_MAX_PACKET)
#define CONNECT_TIMEOUT_US (10 * 1000000LL)
#define EXTRA_SLOTS        2   /* connections waiting for CONNECT / being refused */
#define SLOTS_MAX          (8 + EXTRA_SLOTS)

typedef struct {
    int      fd;            /* -1 = free slot */
    bool     connected;     /* CONNECT accepted: counts as a client */
    bool     closing;       /* close once tx is sent (refused CONNECT) */
    bool     kill;          /* close at once */
    uint8_t *rx;
    size_t   rx_len;
    uint8_t *tx;
    size_t   tx_len;
    int64_t  deadline_us;   /* CONNECT timeout, then keep-alive; 0 = none */
    int64_t  keepalive_us;  /* 1.5 x keep-alive, 0 = none */
    char     id[MQTT_CLIENT_ID_MAX];
    char     addr[16];
    char     subs[MQTT_BROKER_SUBS_MAX][MQTT_BROKER_FILTER_MAX];
    int      nsubs;
} client_t;

typedef struct {
    char     topic[MQTT_BROKER_TOPIC_MAX];
    uint8_t *payload;
    size_t   len;
} retained_t;

static SemaphoreHandle_t s_lock;
static client_t   s_clients[SLOTS_MAX];
static int        s_slots;
static int        s_max_clients;
static retained_t s_retained[MQTT_BROKER_RETAINED_MAX];
static int        s_listen_fd = -1;
static int        s_wake_rx = -1, s_wake_tx = -1;
static uint16_t   s_port;
static bool       s_accepting = true;

static void lock(void)   { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

/* ─────────────────────────── helpers (lock held) ─────────────────────────── */

static void wake(void)
{
    if (s_wake_tx >= 0) {
        uint8_t b = 1;
        send(s_wake_tx, &b, 1, MSG_DONTWAIT);
    }
}

static int connected_count(void)
{
    int n = 0;
    for (int i = 0; i < s_slots; i++) {
        n += s_clients[i].fd >= 0 && s_clients[i].connected && !s_clients[i].kill;
    }
    return n;
}

/* Broker task only. */
static void client_close(client_t *c, const char *why)
{
    if (c->fd < 0) {
        return;
    }
    if (c->connected) {
        ESP_LOGI(TAG, "client %s (%s) left: %s", c->id[0] ? c->id : "?", c->addr, why);
    } else {
        ESP_LOGD(TAG, "connection from %s closed: %s", c->addr, why);
    }
    shutdown(c->fd, SHUT_RDWR);
    close(c->fd);
    free(c->rx);
    free(c->tx);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

/* Broker task only: send what the socket takes now. */
static void client_flush(client_t *c)
{
    if (c->fd < 0 || c->tx_len == 0 || c->kill) {
        return;
    }
    int n = send(c->fd, c->tx, c->tx_len, MSG_DONTWAIT);
    if (n > 0) {
        memmove(c->tx, c->tx + n, c->tx_len - (size_t)n);
        c->tx_len -= (size_t)n;
    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        c->kill = true;
    }
}

/* Room for n more bytes in c's tx buffer? The broker task may flush to
 * make room; other tasks may not touch the socket. */
static bool tx_room(client_t *c, size_t n, bool may_flush)
{
    if (c->tx_len + n <= MQTT_BROKER_TX_BUF) {
        return true;
    }
    if (may_flush) {
        client_flush(c);
        if (c->tx_len + n <= MQTT_BROKER_TX_BUF) {
            return true;
        }
    }
    if (!c->kill) {
        ESP_LOGW(TAG, "client %s (%s) is not reading, dropping it",
                 c->id[0] ? c->id : "?", c->addr);
    }
    c->kill = true;
    return false;
}

static void send_simple(client_t *c, uint8_t type, const uint8_t *body, size_t n)
{
    if (!tx_room(c, 2 + n, true)) {
        return;
    }
    c->tx_len += mqtt_build(c->tx + c->tx_len, MQTT_BROKER_TX_BUF - c->tx_len,
                            type, 0, body, n);
}

static void queue_publish(client_t *c, const char *topic, const uint8_t *payload,
                          size_t len, bool retain, bool may_flush)
{
    size_t need = mqtt_publish_size(topic, len);
    if (!tx_room(c, need, may_flush)) {
        return;
    }
    c->tx_len += mqtt_build_publish(c->tx + c->tx_len, MQTT_BROKER_TX_BUF - c->tx_len,
                                    topic, payload, len, retain);
}

static bool client_wants(const client_t *c, const char *topic)
{
    for (int i = 0; i < c->nsubs; i++) {
        if (mqtt_topic_matches(c->subs[i], topic)) {
            return true;
        }
    }
    return false;
}

static retained_t *retained_find(const char *topic)
{
    for (int i = 0; i < MQTT_BROKER_RETAINED_MAX; i++) {
        if (s_retained[i].payload != NULL && strcmp(s_retained[i].topic, topic) == 0) {
            return &s_retained[i];
        }
    }
    return NULL;
}

static void retained_set(const char *topic, const void *payload, size_t len)
{
    retained_t *r = retained_find(topic);
    if (len == 0) {
        if (r != NULL) {
            free(r->payload);
            memset(r, 0, sizeof(*r));
        }
        return;
    }
    if (strlen(topic) >= MQTT_BROKER_TOPIC_MAX) {
        ESP_LOGW(TAG, "topic too long to retain: %s", topic);
        return;
    }
    if (r == NULL) {
        for (int i = 0; i < MQTT_BROKER_RETAINED_MAX && r == NULL; i++) {
            if (s_retained[i].payload == NULL) {
                r = &s_retained[i];
            }
        }
        if (r == NULL) {
            ESP_LOGW(TAG, "retained table full (%d): %s not retained",
                     MQTT_BROKER_RETAINED_MAX, topic);
            return;
        }
        strcpy(r->topic, topic);
    }
    uint8_t *p = realloc(r->payload, len);
    if (p == NULL) {
        ESP_LOGW(TAG, "out of memory: %s not retained", topic);
        free(r->payload);
        memset(r, 0, sizeof(*r));
        return;
    }
    memcpy(p, payload, len);
    r->payload = p;
    r->len = len;
}

/* ─────────────────────────── packets (broker task, lock held) ─────────────────────────── */

static void on_connect(client_t *c, const uint8_t *body, size_t n)
{
    mqtt_connect_t m;
    if (!mqtt_parse_connect(body, n, &m)) {
        c->kill = true;
        return;
    }
    uint8_t ack[2] = { 0, MQTT_CONNACK_ACCEPTED };
    if (!m.proto_ok) {
        ack[1] = MQTT_CONNACK_BAD_PROTOCOL;
    } else if (!s_accepting) {
        ack[1] = MQTT_CONNACK_UNAVAILABLE;
    } else if (connected_count() >= s_max_clients) {
        ESP_LOGW(TAG, "refusing %s: %d clients connected", c->addr, s_max_clients);
        ack[1] = MQTT_CONNACK_UNAVAILABLE;
    }
    send_simple(c, MQTT_CONNACK, ack, 2);
    if (ack[1] != MQTT_CONNACK_ACCEPTED) {
        c->closing = true;
        return;
    }
    strcpy(c->id, m.client_id);
    c->connected = true;
    c->keepalive_us = (int64_t)m.keepalive * 1500000LL;
    c->deadline_us = c->keepalive_us ? esp_timer_get_time() + c->keepalive_us : 0;
    ESP_LOGI(TAG, "client %s connected from %s (keep-alive %u s, %d of %d)",
             c->id[0] ? c->id : "?", c->addr, m.keepalive, connected_count(),
             s_max_clients);
}

static void on_subscribe(client_t *c, const uint8_t *body, size_t n)
{
    if (n < 2) {
        c->kill = true;
        return;
    }
    uint8_t ack[2 + 32];
    size_t na = 2;
    ack[0] = body[0];
    ack[1] = body[1];
    char granted[MQTT_BROKER_SUBS_MAX][MQTT_BROKER_FILTER_MAX];
    int ng = 0;
    size_t pos = 2;
    for (;;) {
        char f[MQTT_BROKER_FILTER_MAX];
        int r = mqtt_sub_next(body, n, &pos, true, f, sizeof(f));
        if (r == 2) {
            break;
        }
        if (r < 0 || na >= sizeof(ack)) {
            c->kill = true;
            return;
        }
        bool ok = r == 1 && mqtt_filter_valid(f);
        if (ok) {
            int k = 0;
            while (k < c->nsubs && strcmp(c->subs[k], f) != 0) {
                k++;
            }
            if (k == c->nsubs) {
                if (c->nsubs < MQTT_BROKER_SUBS_MAX) {
                    strcpy(c->subs[c->nsubs++], f);
                } else {
                    ok = false; /* no room for another filter */
                }
            }
        }
        if (ok && ng < MQTT_BROKER_SUBS_MAX) {
            strcpy(granted[ng++], f);
        }
        ack[na++] = ok ? 0 : MQTT_SUBACK_FAILURE;
    }
    if (na == 2) {
        c->kill = true; /* SUBSCRIBE without topics */
        return;
    }
    send_simple(c, MQTT_SUBACK, ack, na);
    /* the retained state for the new filters, at once */
    for (int i = 0; i < MQTT_BROKER_RETAINED_MAX && !c->kill; i++) {
        const retained_t *r = &s_retained[i];
        if (r->payload == NULL) {
            continue;
        }
        for (int k = 0; k < ng; k++) {
            if (mqtt_topic_matches(granted[k], r->topic)) {
                queue_publish(c, r->topic, r->payload, r->len, true, true);
                break;
            }
        }
    }
}

static void on_unsubscribe(client_t *c, const uint8_t *body, size_t n)
{
    if (n < 2) {
        c->kill = true;
        return;
    }
    size_t pos = 2;
    for (;;) {
        char f[MQTT_BROKER_FILTER_MAX];
        int r = mqtt_sub_next(body, n, &pos, false, f, sizeof(f));
        if (r == 2) {
            break;
        }
        if (r < 0) {
            c->kill = true;
            return;
        }
        for (int k = 0; r == 1 && k < c->nsubs; k++) {
            if (strcmp(c->subs[k], f) == 0) {
                memmove(c->subs[k], c->subs[k + 1],
                        (size_t)(c->nsubs - k - 1) * sizeof(c->subs[0]));
                c->nsubs--;
                break;
            }
        }
    }
    send_simple(c, MQTT_UNSUBACK, body, 2);
}

static void on_packet(client_t *c, uint8_t type, uint8_t flags,
                      const uint8_t *body, size_t n)
{
    if (!c->connected) {
        if (type != MQTT_CONNECT) {
            ESP_LOGW(TAG, "%s: first packet is not CONNECT", c->addr);
            c->kill = true;
            return;
        }
        on_connect(c, body, n);
        return;
    }
    if (c->keepalive_us) {
        c->deadline_us = esp_timer_get_time() + c->keepalive_us;
    }
    switch (type) {
    case MQTT_PINGREQ:
        send_simple(c, MQTT_PINGRESP, NULL, 0);
        break;
    case MQTT_SUBSCRIBE:
        on_subscribe(c, body, n);
        break;
    case MQTT_UNSUBSCRIBE:
        on_unsubscribe(c, body, n);
        break;
    case MQTT_PUBLISH: {
        /* read-only API: acknowledge as required, then drop */
        int qos;
        uint16_t pid;
        if (!mqtt_parse_publish(flags, body, n, &qos, &pid)) {
            c->kill = true;
            break;
        }
        if (qos) {
            uint8_t id[2] = { (uint8_t)(pid >> 8), (uint8_t)pid };
            send_simple(c, qos == 1 ? MQTT_PUBACK : MQTT_PUBREC, id, 2);
        }
        break;
    }
    case MQTT_PUBREL:
        if (n < 2) {
            c->kill = true;
            break;
        }
        send_simple(c, MQTT_PUBCOMP, body, 2);
        break;
    case MQTT_PUBACK:
    case MQTT_PUBREC:
    case MQTT_PUBCOMP:
        break; /* we never send QoS > 0 */
    case MQTT_DISCONNECT:
        c->kill = true;
        break;
    default:
        ESP_LOGW(TAG, "client %s: unexpected packet type %u", c->addr, type);
        c->kill = true;
        break;
    }
}

/* Read what is there and handle every whole packet. */
static void client_read(client_t *c)
{
    int n = recv(c->fd, c->rx + c->rx_len, RX_BUF - c->rx_len, MSG_DONTWAIT);
    if (n == 0) {
        client_close(c, "closed by the client");
        return;
    }
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            client_close(c, "receive error");
        }
        return;
    }
    c->rx_len += (size_t)n;
    size_t off = 0;
    while (!c->kill && !c->closing) {
        uint8_t type, flags;
        size_t hl, bl;
        mqtt_frame_t f = mqtt_frame(c->rx + off, c->rx_len - off, &type, &flags, &hl, &bl);
        if (f == MQTT_FRAME_NEED_MORE) {
            break;
        }
        if (f != MQTT_FRAME_OK) {
            ESP_LOGW(TAG, "%s: %s", c->addr, f == MQTT_FRAME_TOO_LARGE
                     ? "packet too large (> 4096 bytes)" : "bad remaining length");
            c->kill = true;
            break;
        }
        on_packet(c, type, flags, c->rx + off + hl, bl);
        off += hl + bl;
    }
    if (c->fd >= 0 && off > 0) {
        memmove(c->rx, c->rx + off, c->rx_len - off);
        c->rx_len -= off;
    }
}

static void do_accept(void)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    int fd = accept(s_listen_fd, (struct sockaddr *)&sa, &sl);
    if (fd < 0) {
        return;
    }
    client_t *c = NULL;
    for (int i = 0; i < s_slots && c == NULL; i++) {
        if (s_clients[i].fd < 0) {
            c = &s_clients[i];
        }
    }
    uint8_t *rx = c ? malloc(RX_BUF) : NULL;
    uint8_t *tx = rx ? malloc(MQTT_BROKER_TX_BUF) : NULL;
    if (tx == NULL) {
        ESP_LOGW(TAG, "no room for another connection, closing it");
        free(rx);
        close(fd);
        return;
    }
    int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->rx = rx;
    c->tx = tx;
    c->deadline_us = esp_timer_get_time() + CONNECT_TIMEOUT_US;
    inet_ntoa_r(sa.sin_addr, c->addr, sizeof(c->addr));
}

/* ─────────────────────────── task ─────────────────────────── */

static void broker_task(void *arg)
{
    (void)arg;
    for (;;) {
        fd_set rfds, wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        int maxfd = s_listen_fd;
        FD_SET(s_listen_fd, &rfds);
        if (s_wake_rx >= 0) {
            FD_SET(s_wake_rx, &rfds);
            maxfd = s_wake_rx > maxfd ? s_wake_rx : maxfd;
        }
        lock();
        for (int i = 0; i < s_slots; i++) {
            client_t *c = &s_clients[i];
            if (c->fd < 0) {
                continue;
            }
            if (c->kill) {
                client_close(c, "dropped");
                continue;
            }
            if (c->closing && c->tx_len == 0) {
                client_close(c, "refused");
                continue;
            }
            if (!c->closing) {
                FD_SET(c->fd, &rfds);
            }
            if (c->tx_len > 0) {
                FD_SET(c->fd, &wfds);
            }
            maxfd = c->fd > maxfd ? c->fd : maxfd;
        }
        unlock();

        /* With the wake socket: wake for data / control, else poll. */
        struct timeval tv = { .tv_sec = 0, .tv_usec = s_wake_rx >= 0 ? 500000 : 50000 };
        int n = select(maxfd + 1, &rfds, &wfds, NULL, &tv);
        if (n < 0) {
            if (errno != EINTR) {
                ESP_LOGE(TAG, "select failed: errno %d", errno);
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }
        if (s_wake_rx >= 0 && FD_ISSET(s_wake_rx, &rfds)) {
            uint8_t b[16];
            while (recv(s_wake_rx, b, sizeof(b), MSG_DONTWAIT) > 0) {
            }
        }

        lock();
        if (FD_ISSET(s_listen_fd, &rfds)) {
            do_accept();
        }
        int64_t now = esp_timer_get_time();
        for (int i = 0; i < s_slots; i++) {
            client_t *c = &s_clients[i];
            if (c->fd < 0) {
                continue;
            }
            if (!c->kill && FD_ISSET(c->fd, &rfds)) {
                client_read(c);
            }
            if (c->fd >= 0 && FD_ISSET(c->fd, &wfds)) {
                client_flush(c);
            }
            if (c->fd >= 0 && !c->kill && c->deadline_us && now > c->deadline_us) {
                client_close(c, c->connected ? "keep-alive timeout" : "no CONNECT in time");
            }
        }
        unlock();
    }
}

static void make_wake_pair(void)
{
    int rx = socket(AF_INET, SOCK_DGRAM, 0);
    int tx = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = 0 };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    if (rx >= 0 && tx >= 0 &&
        bind(rx, (struct sockaddr *)&a, sizeof(a)) == 0 &&
        getsockname(rx, (struct sockaddr *)&a, &al) == 0 &&
        connect(tx, (struct sockaddr *)&a, sizeof(a)) == 0) {
        fcntl(rx, F_SETFL, fcntl(rx, F_GETFL, 0) | O_NONBLOCK);
        s_wake_rx = rx;
        s_wake_tx = tx;
        return;
    }
    ESP_LOGW(TAG, "no loopback wake socket (errno %d): polling", errno);
    if (rx >= 0) {
        close(rx);
    }
    if (tx >= 0) {
        close(tx);
    }
}

/* ─────────────────────────── API ─────────────────────────── */

esp_err_t mqtt_broker_start(uint16_t port, int max_clients)
{
    if (s_lock != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (max_clients < 1) {
        max_clients = 1;
    }
    if (max_clients > SLOTS_MAX - EXTRA_SLOTS) {
        max_clients = SLOTS_MAX - EXTRA_SLOTS;
    }
    s_max_clients = max_clients;
    s_slots = max_clients + EXTRA_SLOTS;
    for (int i = 0; i < SLOTS_MAX; i++) {
        s_clients[i].fd = -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGE(TAG, "socket failed: errno %d", errno);
        return ESP_FAIL;
    }
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 4) != 0) {
        ESP_LOGE(TAG, "can't listen on port %u: errno %d", port, errno);
        close(fd);
        return ESP_FAIL;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    s_listen_fd = fd;
    make_wake_pair();

    if (xTaskCreate(&broker_task, "mqtt_broker", 4608, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the broker task");
        close(fd);
        s_listen_fd = -1;
        return ESP_ERR_NO_MEM;
    }
    s_port = port;
    ESP_LOGI(TAG, "MQTT 3.1.1 broker on port %u (QoS 0, retained, max %d clients)",
             port, max_clients);
    return ESP_OK;
}

uint16_t mqtt_broker_port(void)
{
    return s_port;
}

void mqtt_broker_publish(const char *topic, const void *payload, size_t len)
{
    if (s_lock == NULL) {
        return;
    }
    lock();
    retained_set(topic, payload, len);
    bool any = false;
    for (int i = 0; i < s_slots; i++) {
        client_t *c = &s_clients[i];
        if (c->fd >= 0 && c->connected && !c->kill && !c->closing && client_wants(c, topic)) {
            queue_publish(c, topic, payload, len, false, false);
            any = true;
        }
    }
    if (any) {
        wake();
    }
    unlock();
}

void mqtt_broker_set_accepting(bool on)
{
    if (s_lock == NULL) {
        return;
    }
    lock();
    bool was = s_accepting;
    s_accepting = on;
    if (!on) {
        for (int i = 0; i < s_slots; i++) {
            if (s_clients[i].fd >= 0) {
                s_clients[i].kill = true;
            }
        }
        wake();
    }
    unlock();
    if (was != on) {
        ESP_LOGW(TAG, "MT: broker %s", on ? "accepting clients again"
                                          : "off: clients dropped, new ones refused");
    }
}

void mqtt_broker_drop_clients(void)
{
    if (s_lock == NULL) {
        return;
    }
    lock();
    for (int i = 0; i < s_slots; i++) {
        if (s_clients[i].fd >= 0) {
            s_clients[i].kill = true;
        }
    }
    wake();
    unlock();
}

int mqtt_broker_client_count(void)
{
    if (s_lock == NULL) {
        return 0;
    }
    lock();
    int n = connected_count();
    unlock();
    return n;
}

int mqtt_broker_retained_topics(char (*topics)[MQTT_BROKER_TOPIC_MAX], int max)
{
    if (s_lock == NULL) {
        return 0;
    }
    int n = 0;
    lock();
    for (int i = 0; i < MQTT_BROKER_RETAINED_MAX && n < max; i++) {
        if (s_retained[i].payload != NULL) {
            strcpy(topics[n++], s_retained[i].topic);
        }
    }
    unlock();
    return n;
}
