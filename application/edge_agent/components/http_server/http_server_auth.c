/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http_server_priv.h"
#include "mbedtls/base64.h"

#define AUTH_HEADER_MAX     256
#define AUTH_BASIC_PREFIX   "Basic "
#define AUTH_FAIL_DELAY_MS  300

static const char *TAG = "http_auth";

typedef struct {
    esp_err_t (*handler)(httpd_req_t *req);
    void *user_ctx;
    bool is_websocket;
} http_guarded_route_t;

/* Admin password = AP password; empty means the panel stays open (first-time setup). */
static char s_password[APP_CONFIG_STR_LEN];

void http_server_auth_refresh(void)
{
    http_server_ctx_t *ctx = http_server_ctx();
    app_config_t *config = calloc(1, sizeof(*config));

    if (!config) {
        return;
    }
    if (ctx->services.load_config && ctx->services.load_config(config) == ESP_OK) {
        strlcpy(s_password, config->ap_password, sizeof(s_password));
        ESP_LOGI(TAG, "HTTP authentication %s", s_password[0] ? "enabled" : "DISABLED (ap_password is empty)");
    }
    free(config);
}

/* Constant-time comparison so response timing does not leak the password. */
static bool auth_equals(const char *a, const char *b)
{
    size_t la = strlen(a);
    size_t lb = strlen(b);
    unsigned char diff = (unsigned char)(la ^ lb);

    for (size_t i = 0; i < la; i++) {
        diff |= (unsigned char)(a[i] ^ b[i % (lb ? lb : 1)]);
    }
    return diff == 0 && lb > 0;
}

static bool auth_request_allowed(httpd_req_t *req)
{
    char header[AUTH_HEADER_MAX];
    unsigned char decoded[AUTH_HEADER_MAX];
    size_t olen = 0;
    const char *b64;
    char *colon;

    if (s_password[0] == '\0') {
        return true;
    }
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) != ESP_OK ||
            strncmp(header, AUTH_BASIC_PREFIX, strlen(AUTH_BASIC_PREFIX)) != 0) {
        return false;
    }
    b64 = header + strlen(AUTH_BASIC_PREFIX);
    if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &olen, (const unsigned char *)b64, strlen(b64)) != 0) {
        return false;
    }
    decoded[olen] = '\0';
    colon = strchr((char *)decoded, ':');
    return colon && auth_equals(colon + 1, s_password);
}

static esp_err_t auth_guard_handler(httpd_req_t *req)
{
    http_guarded_route_t *route = (http_guarded_route_t *)req->user_ctx;

    /* WebSocket frames arrive on an already authenticated connection. */
    const bool ws_frame = route->is_websocket && req->method != HTTP_GET;

    if (!ws_frame && !auth_request_allowed(req)) {
        vTaskDelay(pdMS_TO_TICKS(AUTH_FAIL_DELAY_MS));
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP-Claw\"");
        httpd_resp_set_hdr(req, "Connection", "close");
        return httpd_resp_send(req, "Unauthorized", HTTPD_RESP_USE_STRLEN);
    }
    req->user_ctx = route->user_ctx;
    return route->handler(req);
}

esp_err_t http_server_register_guarded(httpd_handle_t server, const httpd_uri_t *uri)
{
    http_guarded_route_t *route = calloc(1, sizeof(*route));
    httpd_uri_t guarded;

    if (!route) {
        return ESP_ERR_NO_MEM;
    }
    route->handler = uri->handler;
    route->user_ctx = uri->user_ctx;
    route->is_websocket = uri->is_websocket;
    guarded = *uri;
    guarded.handler = auth_guard_handler;
    guarded.user_ctx = route;
    return httpd_register_uri_handler(server, &guarded);
}
