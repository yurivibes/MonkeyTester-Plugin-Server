/*
 * http_server.c — the server's HTTP API (docs/server-protocol.md sections 2, 4):
 *
 *   POST   /report                  sensor -> server reading (registers it)
 *   GET    /info.json               {"proto":1,"role":"server",...}
 *   GET    /devices                 every known sensor, sorted by mac
 *   GET    /devices/<mac>           one entry, 404 if unknown
 *   GET    /devices/<mac>/history   last 3 h, one point per minute
 *   DELETE /devices/<mac>           forget it (registry + history)
 *
 * Test builds (CONFIG_MT_CONTROL) put every route behind the MT rule gate
 * (docs/mt-control.md): a rule can answer instead, hold the request
 * (delay / hang), or (`sequence`) let the real handler answer with every
 * temperature_c replaced. Handlers therefore take a temp_override.
 */

#include "http_server.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "server.h"
#include "server_core.h"
#include "mt_control.h"
#include "mt_rules.h"
#include "wifi.h"

static const char *TAG = "http";

#define DEVICES_PREFIX     "/devices/"
#define DEVICES_PREFIX_LEN 9
#define HISTORY_SUFFIX     "/history"
#define HISTORY_SUFFIX_LEN 8

/* A real handler. temp_override: MT `sequence` value or NULL. */
typedef esp_err_t (*server_handler_fn)(httpd_req_t *req, const float *temp_override);

typedef struct {
    server_handler_fn fn; /* NULL: catch-all (404 without a rule) */
} route_t;

static esp_err_t send_json(httpd_req_t *req, int status, const char *body,
                           size_t len)
{
    char line[40];
    httpd_resp_set_status(req, mt_status_line(status, line, sizeof(line)));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, (ssize_t)len);
}

static esp_err_t send_error(httpd_req_t *req, int status, const char *msg)
{
    char body[96];
    size_t n = server_json_error(msg, body, sizeof(body));
    return send_json(req, status, body, n);
}

/* ─────────────────────────── handlers ─────────────────────────── */

static esp_err_t h_info(httpd_req_t *req, const float *ovr)
{
    (void)ovr; /* no temperature in /info.json */
    char buf[SERVER_JSON_INFO_MAX];
    size_t n = server_info_json(buf, sizeof(buf));
    return send_json(req, 200, buf, n);
}

static esp_err_t h_devices(httpd_req_t *req, const float *ovr)
{
    size_t len = 0;
    char *buf = server_devices_json(ovr, &len);
    if (buf == NULL) {
        return send_error(req, 500, "out of memory");
    }
    esp_err_t rc = send_json(req, 200, buf, len);
    free(buf);
    return rc;
}

/* "/devices/<mac>[/history][?query]" -> normalised mac + history flag.
 * False if the path has some other shape. */
static bool parse_device_path(const char *uri, char *mac, bool *history,
                              bool *mac_ok)
{
    if (strncmp(uri, DEVICES_PREFIX, DEVICES_PREFIX_LEN) != 0) {
        return false;
    }
    const char *rest = uri + DEVICES_PREFIX_LEN;
    size_t len = strcspn(rest, "?");
    const char *slash = memchr(rest, '/', len);
    size_t mac_len = slash ? (size_t)(slash - rest) : len;
    if (slash != NULL) {
        if (len - mac_len != HISTORY_SUFFIX_LEN ||
            strncmp(slash, HISTORY_SUFFIX, HISTORY_SUFFIX_LEN) != 0) {
            return false;
        }
        *history = true;
    } else {
        *history = false;
    }
    if (mac_len == 0) {
        return false;
    }
    *mac_ok = server_mac_normalize(rest, mac_len, mac);
    return true;
}

static esp_err_t h_device_get(httpd_req_t *req, const float *ovr)
{
    char mac[SERVER_MAC_STR_LEN + 1];
    bool history = false, mac_ok = false;
    if (!parse_device_path(req->uri, mac, &history, &mac_ok)) {
        return send_error(req, 404, "not found");
    }
    if (!mac_ok) {
        return send_error(req, 404, "unknown device");
    }
    char *buf = NULL;
    size_t len = 0;
    int status = server_device_json(mac, history, ovr, &buf, &len);
    if (buf == NULL) {
        return send_error(req, 500, "out of memory");
    }
    esp_err_t rc = send_json(req, status, buf, len);
    free(buf);
    return rc;
}

static esp_err_t h_device_delete(httpd_req_t *req, const float *ovr)
{
    (void)ovr;
    char mac[SERVER_MAC_STR_LEN + 1];
    bool history = false, mac_ok = false;
    if (!parse_device_path(req->uri, mac, &history, &mac_ok) || history) {
        return send_error(req, 404, "not found");
    }
    if (!mac_ok || !server_forget(mac)) {
        return send_error(req, 404, "unknown device");
    }
    static const char ok[] = "{\"ok\":true}";
    return send_json(req, 200, ok, sizeof(ok) - 1);
}

static esp_err_t h_report(httpd_req_t *req, const float *ovr)
{
    if (req->content_len > SERVER_REPORT_BODY_MAX) {
        send_error(req, 400, "body too long");
        return ESP_FAIL; /* close: the unread body would follow */
    }
    char body[SERVER_REPORT_BODY_MAX + 1];
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            return ESP_FAIL;
        }
        got += (size_t)n;
    }
    body[got] = '\0';

    char resp[128];
    int status = server_post_report(body, ovr, resp, sizeof(resp));
    ESP_LOGD(TAG, "POST /report -> %d", status);
    return send_json(req, status, resp, strlen(resp));
}

static esp_err_t not_found(httpd_req_t *req)
{
    return send_error(req, 404, "not found");
}

/* ─────────────────────── MT control rule gate ─────────────────────── */
/*
 * Test builds (MT_CONTROL, docs/mt-control.md): every route is registered
 * through mt_gate_handler with its route_t as user_ctx, plus wildcard GET,
 * POST and DELETE catch-alls ("/" + "*", registered last, fn NULL) so
 * rules can answer paths the server does not serve. The gate takes the rule
 * for method + path (once per request: a `sequence` moves on exactly once);
 * with none, the real handler runs (404 for the catch-all).
 *
 *   <status> [<body>]      answered right here
 *   sequence <t> ...       the real handler, with every temperature_c = t
 *                          (POST /report: the report is stored with t)
 *   delay <ms> ... / hang  the request is detached with
 *                          httpd_req_async_handler_begin() and queued to
 *                          mt_held_task, so the server task keeps serving
 *
 * mt_held_task polls its held requests: a delay is answered when due; a
 * hang re-checks the rule table and, once the hang rule is gone or
 * replaced, serves the request by the current table; after MT_HANG_MAX_S
 * the connection is closed unanswered.
 */
#if CONFIG_MT_CONTROL
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_timer.h"

typedef struct {
    httpd_req_t    *req;
    server_handler_fn  fn;
    mt_rule_t       rule;        /* the hang or delay rule being applied */
    int64_t         deadline_us; /* delay: answer at; hang: close at */
} mt_held_t;

typedef enum { MT_STEP_PENDING, MT_STEP_DONE, MT_STEP_CLOSE } mt_step_t;

#define MT_HELD_MAX 6
static QueueHandle_t s_mt_held_q = NULL;

static mt_method_t mt_req_method(const httpd_req_t *req)
{
    switch (req->method) {
    case HTTP_POST:   return MT_M_POST;
    case HTTP_DELETE: return MT_M_DELETE;
    default:          return MT_M_GET;
    }
}

static void mt_drain_body(httpd_req_t *req)
{
    char scratch[64];
    int remaining = (int)req->content_len;
    while (remaining > 0) {
        int n = httpd_req_recv(req, scratch,
                               remaining < (int)sizeof(scratch)
                                   ? (size_t)remaining : sizeof(scratch));
        if (n <= 0) {
            break;
        }
        remaining -= n;
    }
}

/* Answer by rule. */
static esp_err_t mt_send_rule(httpd_req_t *req, server_handler_fn fn,
                              const mt_rule_t *r)
{
    if (r->action == MT_ACT_SEQUENCE) {
        float temp = r->seq[r->seq_pos];
        ESP_LOGW(TAG, "MT rule: %s %s -> sequence %.3f (%d of %d)",
                 http_method_str(req->method), req->uri, temp,
                 r->seq_pos + 1, r->seq_n);
        return fn ? fn(req, &temp) : not_found(req);
    }

    /* The request body is read and dropped so the connection stays
     * usable for the next request. */
    mt_drain_body(req);
    char ip[16];
    wifi_get_sta_ip(ip, sizeof(ip));
    mt_vars_t vars = {
        .device = server_device_name(),
        .mac    = server_mac_str(),
        .ip     = ip,
        .ts_ms  = (long long)server_now().epoch_ms,
    };
    char body[512];
    size_t len = mt_body_expand(r->body, &vars, body, sizeof(body));
    char status[40];
    ESP_LOGW(TAG, "MT rule: %s %s -> %d", http_method_str(req->method),
             req->uri, r->status);
    httpd_resp_set_status(req, mt_status_line(r->status, status, sizeof(status)));
    httpd_resp_set_type(req, mt_body_content_type(r->body));
    return httpd_resp_send(req, body, (ssize_t)len);
}

/* Serve by the current rule table: rule response or the real handler. */
static esp_err_t mt_serve_current(httpd_req_t *req, server_handler_fn fn,
                                  const mt_rule_t *rule)
{
    if (rule != NULL) {
        return mt_send_rule(req, fn, rule);
    }
    return fn ? fn(req, NULL) : not_found(req);
}

/* Advance one held request. */
static mt_step_t mt_held_step(mt_held_t *h)
{
    int64_t now = esp_timer_get_time();
    if (h->rule.action == MT_ACT_DELAY) {
        if (now < h->deadline_us) {
            return MT_STEP_PENDING;
        }
        mt_send_rule(h->req, h->fn, &h->rule);
        return MT_STEP_DONE;
    }

    /* Hang: held while a hang rule still matches. */
    mt_rule_t cur;
    bool has = mt_http_rule(mt_req_method(h->req), h->req->uri, &cur);
    if (has && cur.action == MT_ACT_HANG) {
        return now < h->deadline_us ? MT_STEP_PENDING : MT_STEP_CLOSE;
    }
    if (has && cur.action == MT_ACT_DELAY && cur.delay_ms > 0) {
        h->rule = cur;
        h->deadline_us = now + (int64_t)cur.delay_ms * 1000;
        return MT_STEP_PENDING;
    }
    ESP_LOGI(TAG, "MT: releasing held request %s", h->req->uri);
    mt_serve_current(h->req, h->fn, has ? &cur : NULL);
    return MT_STEP_DONE;
}

static void mt_held_finish(mt_held_t *h, mt_step_t st)
{
    httpd_handle_t hd = h->req->handle;
    int fd = httpd_req_to_sockfd(h->req);
    httpd_req_async_handler_complete(h->req);
    if (st == MT_STEP_CLOSE) {
        ESP_LOGW(TAG, "MT: hang timed out, closing connection");
        httpd_sess_trigger_close(hd, fd);
    }
    h->req = NULL;
}

static void mt_held_task(void *arg)
{
    static mt_held_t held[MT_HELD_MAX];
    for (;;) {
        int used = 0;
        for (int i = 0; i < MT_HELD_MAX; i++) {
            used += held[i].req != NULL;
        }
        /* Take new requests while there is room; block only when idle. */
        TickType_t wait = used ? pdMS_TO_TICKS(20) : portMAX_DELAY;
        for (int i = 0; i < MT_HELD_MAX; i++) {
            if (held[i].req == NULL) {
                if (xQueueReceive(s_mt_held_q, &held[i], wait) != pdTRUE) {
                    break;
                }
                wait = 0;
            }
        }
        if (used == MT_HELD_MAX) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        for (int i = 0; i < MT_HELD_MAX; i++) {
            if (held[i].req != NULL) {
                mt_step_t st = mt_held_step(&held[i]);
                if (st != MT_STEP_PENDING) {
                    mt_held_finish(&held[i], st);
                }
            }
        }
    }
}

static esp_err_t gate_handler(httpd_req_t *req)
{
    const route_t *route = (const route_t *)req->user_ctx;
    mt_held_t h = { .req = req, .fn = route->fn };
    if (!mt_http_rule(mt_req_method(req), req->uri, &h.rule)) {
        return mt_serve_current(req, route->fn, NULL);
    }
    /* Answered right away. A sequence must be: taking its rule again
     * (the held path re-reads the table) would skip a value. */
    if (h.rule.action == MT_ACT_RESPOND || h.rule.action == MT_ACT_SEQUENCE ||
        (h.rule.action == MT_ACT_DELAY && h.rule.delay_ms == 0)) {
        return mt_send_rule(req, route->fn, &h.rule);
    }

    int64_t wait_us = h.rule.action == MT_ACT_HANG
                          ? (int64_t)MT_HANG_MAX_S * 1000000
                          : (int64_t)h.rule.delay_ms * 1000;
    ESP_LOGW(TAG, "MT rule: holding %s %s (%s)", http_method_str(req->method),
             req->uri, h.rule.action == MT_ACT_HANG ? "hang" : "delay");
    h.deadline_us = esp_timer_get_time() + wait_us;

    httpd_req_t *copy = NULL;
    if (s_mt_held_q != NULL &&
        httpd_req_async_handler_begin(req, &copy) == ESP_OK) {
        h.req = copy;
        if (xQueueSend(s_mt_held_q, &h, 0) == pdTRUE) {
            return ESP_OK;
        }
        /* Queue full: undo the detach and wait on the server task. */
        httpd_req_async_handler_complete(copy);
        h.req = req;
    }
    for (;;) {
        mt_step_t st = mt_held_step(&h);
        if (st == MT_STEP_DONE) {
            return ESP_OK;
        }
        if (st == MT_STEP_CLOSE) {
            return ESP_FAIL; /* httpd closes the connection */
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

#else /* !CONFIG_MT_CONTROL */

static esp_err_t gate_handler(httpd_req_t *req)
{
    const route_t *route = (const route_t *)req->user_ctx;
    return route->fn ? route->fn(req, NULL) : not_found(req);
}

#endif /* CONFIG_MT_CONTROL */

/* ─────────────────────────── start ─────────────────────────── */

/* Static storage: user_ctx must outlive http_server_start. */
static const route_t R_INFO          = { h_info };
static const route_t R_DEVICES       = { h_devices };
static const route_t R_DEVICE_GET    = { h_device_get };
static const route_t R_DEVICE_DELETE = { h_device_delete };
static const route_t R_REPORT        = { h_report };

static void reg(httpd_handle_t hd, const char *uri, httpd_method_t method,
                const route_t *route)
{
    httpd_uri_t u = {
        .uri = uri, .method = method,
        .handler = gate_handler, .user_ctx = (void *)route,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(hd, &u));
}

void http_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port       = CONFIG_HTTP_PORT;
    config.max_open_sockets  = 7;  /* up to 16 sensors + the app: short-lived */
    config.stack_size        = 8192;
    config.lru_purge_enable  = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    config.max_uri_handlers  = 12;
    /* /devices/<mac>[/history] (and the MT catch-alls). Exact routes are
     * registered first and win. */
    config.uri_match_fn      = httpd_uri_match_wildcard;

    static httpd_handle_t s_httpd = NULL;
    if (httpd_start(&s_httpd, &config) != ESP_OK) {
        ESP_LOGE(TAG, "failed to start HTTP server on port %d", CONFIG_HTTP_PORT);
        return;
    }

#if CONFIG_MT_CONTROL
    s_mt_held_q = xQueueCreate(MT_HELD_MAX, sizeof(mt_held_t));
    if (s_mt_held_q == NULL ||
        xTaskCreate(&mt_held_task, "mt_http_held", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "MT control: held-request worker not started; "
                      "hang/delay rules will block the server task");
        s_mt_held_q = NULL;
    }
#endif

    reg(s_httpd, "/report",    HTTP_POST,   &R_REPORT);
    reg(s_httpd, "/info.json", HTTP_GET,    &R_INFO);
    reg(s_httpd, "/devices",   HTTP_GET,    &R_DEVICES);
    reg(s_httpd, "/devices/*", HTTP_GET,    &R_DEVICE_GET);
    reg(s_httpd, "/devices/*", HTTP_DELETE, &R_DEVICE_DELETE);
#if CONFIG_MT_CONTROL
    /* Registered last: real routes win when no rule matches. */
    static const route_t R_CATCH_ALL = { NULL };
    reg(s_httpd, "/*", HTTP_GET,    &R_CATCH_ALL);
    reg(s_httpd, "/*", HTTP_POST,   &R_CATCH_ALL);
    reg(s_httpd, "/*", HTTP_DELETE, &R_CATCH_ALL);
#endif
    ESP_LOGI(TAG, "HTTP server on port %d: POST /report, GET /info.json, "
                  "GET /devices[/<mac>[/history]], DELETE /devices/<mac>",
             CONFIG_HTTP_PORT);
}
