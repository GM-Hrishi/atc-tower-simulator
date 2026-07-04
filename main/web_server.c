/*
 * web_server.c — HTTP server + WebSocket endpoint for the ATC Tower
 *
 * Handles:
 *   GET /  — serves the embedded browser client HTML
 *   /ws    — WebSocket endpoint for both:
 *            - TEXT frames: JSON control messages (JOIN, CHANNEL_SELECT, PTT_START/END)
 *            - BINARY frames: audio data relay
 *
 * Uses the ESP-IDF esp_http_server component with WebSocket support enabled
 * (CONFIG_HTTPD_WS_SUPPORT=y in sdkconfig).
 */

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/semphr.h"
#include <esp_https_server.h>
#include "web_server.h"
#include "tower_state.h"
#include "audio_relay.h"

static const char *TAG = "WEB_SERVER";
static SemaphoreHandle_t ws_send_mutex = NULL;

/* ---------- Embedded HTML (linked via EMBED_TXTFILES in CMakeLists.txt) ---------- */
extern const uint8_t web_client_html_start[] asm("_binary_web_client_html_start");
extern const uint8_t web_client_html_end[]   asm("_binary_web_client_html_end");

extern const uint8_t admin_html_start[] asm("_binary_admin_html_start");
extern const uint8_t admin_html_end[]   asm("_binary_admin_html_end");

extern const uint8_t server_cert_pem_start[] asm("_binary_server_cert_pem_start");
extern const uint8_t server_cert_pem_end[]   asm("_binary_server_cert_pem_end");
extern const uint8_t server_key_pem_start[]  asm("_binary_server_key_pem_start");
extern const uint8_t server_key_pem_end[]    asm("_binary_server_key_pem_end");
static httpd_handle_t server = NULL;

/* ====================== JSON parsing helpers ====================== */
/*
 * Minimal JSON string extraction — avoids pulling in a full JSON library.
 * These are safe for our well-defined protocol messages but NOT for
 * arbitrary/untrusted JSON. Sufficient for this classroom use case.
 */
static int json_get_string(const char *json, const char *key, char *out, int max_len)
{
    char search[64];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = strstr(json, search);
    if (!p) return -1;

    p += strlen(search);
    /* Skip optional whitespace and colon */
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (*p != '"') return -1;
    p++; /* skip opening quote */

    int i = 0;
    while (*p && *p != '"' && i < max_len - 1) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i;
}


static int64_t ptt_start_times[128] = {0};

#define SAFE_WS_POOL_SIZE 8
#define SAFE_WS_MAX_LEN 16384
static uint8_t safe_ws_pool[SAFE_WS_POOL_SIZE][SAFE_WS_MAX_LEN];
static int safe_ws_idx = 0;

static void handle_disconnect_with_roster(int fd);

esp_err_t safe_ws_send_async(httpd_handle_t hd, int fd, httpd_ws_type_t type, const uint8_t *payload, size_t len)
{
    if (xSemaphoreTakeRecursive(ws_send_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "safe_ws_send_async: mutex timeout for fd=%d", fd);
        return ESP_FAIL;
    }

    if (len > SAFE_WS_MAX_LEN) {
        ESP_LOGW(TAG, "safe_ws_send_async payload too large: len=%d max=%d fd=%d", (int)len, SAFE_WS_MAX_LEN, fd);
        xSemaphoreGiveRecursive(ws_send_mutex);
        return ESP_ERR_NO_MEM;
    }
    int idx = safe_ws_idx;
    safe_ws_idx = (safe_ws_idx + 1) % SAFE_WS_POOL_SIZE;
    if (payload && len > 0) {
        memcpy(safe_ws_pool[idx], payload, len);
    }
    httpd_ws_frame_t ws_frame = {
        .type    = type,
        .payload = (payload && len > 0) ? safe_ws_pool[idx] : NULL,
        .len     = len,
        .final   = true
    };
    esp_err_t ret = httpd_ws_send_frame_async(hd, fd, &ws_frame);
    if (ret != ESP_OK) {
        /* Note: handle_disconnect_with_roster calls broadcast_text which calls safe_ws_send_async again.
         * This is sequential recursion through different fds, not the same fd twice, so it is safe.
         * However, this function is not reentrant-safe for the SAME fd and shouldn't be called concurrently. */
        ESP_LOGW(TAG, "safe_ws_send_async: send failed for fd=%d (%s), evicting dead connection", fd, esp_err_to_name(ret));
        httpd_sess_trigger_close(hd, fd);
        handle_disconnect_with_roster(fd);
    }
    xSemaphoreGiveRecursive(ws_send_mutex);
    return ret;
}

static void send_text(httpd_handle_t hd, int fd, const char *text)
{
    safe_ws_send_async(hd, fd, HTTPD_WS_TYPE_TEXT, (const uint8_t *)text, strlen(text));
}

static void broadcast_text(const char *text)
{
    int fds[16];
    int count = tower_get_all_client_fds(fds, 16);
    for (int i = 0; i < count; i++) {
        if (fds[i] != -1) {
            safe_ws_send_async(server, fds[i], HTTPD_WS_TYPE_TEXT, (const uint8_t *)text, strlen(text));
        }
    }
}

static void broadcast_log_event(const char *event_type, const char *role, const char *detail)
{
    tower_log_event(event_type, role, detail);
    int64_t ms = esp_timer_get_time() / 1000;
    char buf[256];
    snprintf(buf, sizeof(buf), "{\"type\":\"log_event\",\"timestamp\":%lld,\"event\":\"%s\",\"role\":\"%s\",\"detail\":\"%s\"}",
             (long long)ms, event_type ? event_type : "", role ? role : "", detail ? detail : "");
    broadcast_text(buf);
}

static void handle_disconnect_with_roster(int fd)
{
    tower_client_t *c = tower_get_client_by_fd(fd);
    if (c && c->active && c->role_name[0] != '\0') {
        broadcast_log_event("DISCONNECT", c->role_name, "");
    }
    tower_handle_disconnect(fd);
    char roster_json[768];
    tower_state_get_roster(roster_json, sizeof(roster_json));
    char broadcast_buf[1024];
    snprintf(broadcast_buf, sizeof(broadcast_buf), "{\"type\":\"roster_update\",\"roster\":%s}", roster_json);
    broadcast_text(broadcast_buf);
}

/* ====================== GET /favicon.ico handler ====================== */
static esp_err_t favicon_get_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static const httpd_uri_t favicon_uri = {
    .uri       = "/favicon.ico",
    .method    = HTTP_GET,
    .handler   = favicon_get_handler,
    .user_ctx  = NULL
};

/* ====================== GET / handler ====================== */
static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = web_client_html_end - web_client_html_start;
    httpd_resp_send(req, (const char *)web_client_html_start, len);
    return ESP_OK;
}

static const httpd_uri_t root_uri = {
    .uri       = "/",
    .method    = HTTP_GET,
    .handler   = root_get_handler,
    .user_ctx  = NULL
};

static esp_err_t admin_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = admin_html_end - admin_html_start;
    httpd_resp_send(req, (const char *)admin_html_start, len);
    return ESP_OK;
}

static const httpd_uri_t admin_uri = {
    .uri       = "/admin",
    .method    = HTTP_GET,
    .handler   = admin_get_handler,
    .user_ctx  = NULL
};

static esp_err_t export_csv_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/csv");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"tower_log.csv\"");
    
    char *csv_buf = malloc(16384);
    if (!csv_buf) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    
    tower_state_get_log_csv(csv_buf, 16384);
    httpd_resp_send(req, csv_buf, HTTPD_RESP_USE_STRLEN);
    free(csv_buf);
    return ESP_OK;
}

static const httpd_uri_t export_csv_uri = {
    .uri       = "/admin/export.csv",
    .method    = HTTP_GET,
    .handler   = export_csv_handler,
    .user_ctx  = NULL
};

/* ====================== WebSocket handler ====================== */

/*
 * Handle incoming WebSocket frames (both text and binary).
 * This handler is called for:
 *   - Initial WebSocket handshake (method check is done by esp_http_server)
 *   - Each subsequent TEXT or BINARY frame from the client
 */
static esp_err_t ws_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "ws_handler entry: %lu bytes free (largest block: %lu)",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
             
    /* On initial handshake (GET request), just accept the upgrade */
    if (req->method == HTTP_GET) {
        int fd = httpd_req_to_sockfd(req);
        ESP_LOGI(TAG, "WebSocket handshake from fd=%d", fd);
        return ESP_OK;
    }

    /* Receive the WebSocket frame */
    httpd_ws_frame_t ws_pkt;
    memset(&ws_pkt, 0, sizeof(ws_pkt));

    /* First call with len=0 to get the frame length */
    esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "ws recv frame length failed: %s", esp_err_to_name(ret));
        return ret;
    }

    if (ws_pkt.len == 0) {
        /* Empty frame — could be a close or ping, handle gracefully */
        if (ws_pkt.type == HTTPD_WS_TYPE_CLOSE) {
            int fd = httpd_req_to_sockfd(req);
            ESP_LOGI(TAG, "WebSocket CLOSE from fd=%d", fd);
            handle_disconnect_with_roster(fd);
        }
        return ESP_OK;
    }

    /* Allocate buffer for the payload */
    uint8_t *buf = calloc(1, ws_pkt.len + 1); /* +1 for null terminator on text */
    if (!buf) {
        ESP_LOGE(TAG, "ws malloc failed for %u bytes", (unsigned)ws_pkt.len);
        return ESP_ERR_NO_MEM;
    }
    ws_pkt.payload = buf;

    /* Second call to actually receive the data */
    ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "ws recv frame data failed: %s", esp_err_to_name(ret));
        free(buf);
        return ret;
    }

    int fd = httpd_req_to_sockfd(req);

    if (ws_pkt.type == HTTPD_WS_TYPE_TEXT) {
        /* ---------- TEXT frame: JSON control message ---------- */
        buf[ws_pkt.len] = '\0'; /* ensure null-terminated */
        const char *json = (const char *)buf;

        char msg_type[32] = {0};
        json_get_string(json, "type", msg_type, sizeof(msg_type));

        if (strcmp(msg_type, "JOIN") == 0) {
            char name[MAX_NAME_LEN] = {0};
            char role[MAX_ROLE_LEN] = {0};
            json_get_string(json, "name", name, sizeof(name));
            json_get_string(json, "role", role, sizeof(role));
            if (name[0] == '\0') strncpy(name, "Anonymous", sizeof(name));
            if (role[0] == '\0') strncpy(role, "pilot", sizeof(role));
            tower_handle_join(server, fd, name, role);

        } else if (strcmp(msg_type, "join") == 0) {
            char role[MAX_ROLE_LEN] = {0};
            json_get_string(json, "role", role, sizeof(role));
            if (role[0] == '\0') {
                char reply[64];
                snprintf(reply, sizeof(reply), "{\"type\":\"join_taken\",\"role\":\"\"}");
                send_text(server, fd, reply);
            } else {
                if (tower_state_claim_role(role, fd)) {
                    tower_client_t *c = tower_get_client_by_fd(fd);
                    int numeric_id = c ? c->numeric_id : 0;
                    char reply[128];
                    snprintf(reply, sizeof(reply), "{\"type\":\"join_ok\",\"role\":\"%s\",\"numeric_id\":%d}", role, numeric_id);
                    send_text(server, fd, reply);

                    broadcast_log_event("JOIN", role, "");

                    char roster_json[768];
                    tower_state_get_roster(roster_json, sizeof(roster_json));
                    char broadcast_buf[1024];
                    snprintf(broadcast_buf, sizeof(broadcast_buf), "{\"type\":\"roster_update\",\"roster\":%s}", roster_json);
                    broadcast_text(broadcast_buf);
                } else {
                    char reply[64];
                    snprintf(reply, sizeof(reply), "{\"type\":\"join_taken\",\"role\":\"%s\"}", role);
                    send_text(server, fd, reply);
                }
            }

        } else if (strcmp(msg_type, "leave") == 0) {
            tower_client_t *c = tower_get_client_by_fd(fd);
            if (c) {
                broadcast_log_event("DISCONNECT", c->role_name, "");
            }
            tower_state_release_role(fd);
            char roster_json[768];
            tower_state_get_roster(roster_json, sizeof(roster_json));
            char broadcast_buf[1024];
            snprintf(broadcast_buf, sizeof(broadcast_buf), "{\"type\":\"roster_update\",\"roster\":%s}", roster_json);
            broadcast_text(broadcast_buf);

        } else if (strcmp(msg_type, "ptt_start") == 0) {
            char calling[32] = {0};
            json_get_string(json, "calling", calling, sizeof(calling));
            
            tower_client_t *c = tower_get_client_by_fd(fd);
            char role_name[16] = {0};
            if (c) strncpy(role_name, c->role_name, sizeof(role_name)-1);
            
            if (tower_try_start_ptt(fd)) {
                if (tower_state_try_start_transmit(fd, calling)) {
                    if (fd >= 0 && fd < 128) {
                        ptt_start_times[fd] = esp_timer_get_time();
                    }
                    broadcast_log_event("PTT_START", role_name, "");
                    char broadcast_buf[256];
                    snprintf(broadcast_buf, sizeof(broadcast_buf),
                             "{\"type\":\"transmit_start\",\"by\":\"%s\",\"calling\":\"%s\"}",
                             role_name, calling);
                    broadcast_text(broadcast_buf);
                }
            } else {
                const char* active_role = tower_get_active_talker_name();
                broadcast_log_event("PTT_DENIED", role_name, active_role ? active_role : "unknown");
                send_text(server, fd, "{\"type\":\"ptt_denied\",\"reason\":\"channel busy\"}");
            }

        } else if (strcmp(msg_type, "ptt_stop") == 0) {
            tower_client_t *c = tower_get_client_by_fd(fd);
            char role_name[16] = {0};
            char calling_target[16] = {0};
            if (c) {
                strncpy(role_name, c->role_name, sizeof(role_name)-1);
                strncpy(calling_target, c->calling_target, sizeof(calling_target)-1);
            }
            
            
            tower_stop_ptt(fd);
            tower_state_stop_transmit(fd);
            
            char broadcast_buf[256];
            snprintf(broadcast_buf, sizeof(broadcast_buf),
                     "{\"type\":\"transmit_stop\",\"by\":\"%s\"}", role_name);
            broadcast_text(broadcast_buf);
            
            if (fd >= 0 && fd < 128 && ptt_start_times[fd] > 0) {
                int64_t duration_us = esp_timer_get_time() - ptt_start_times[fd];
                int duration_ms = (int)(duration_us / 1000);
                ptt_start_times[fd] = 0;
                
                char dur_str[32];
                snprintf(dur_str, sizeof(dur_str), "%d", duration_ms);
                broadcast_log_event("PTT_STOP", role_name, dur_str);
                
                int64_t timestamp_ms = esp_timer_get_time() / 1000;
                
                char comm_log_buf[300];
                snprintf(comm_log_buf, sizeof(comm_log_buf),
                         "{\"type\":\"comm_log\",\"by\":\"%s\",\"calling\":\"%s\",\"timestamp\":%lld,\"duration_ms\":%d}",
                         role_name, calling_target, (long long)timestamp_ms, duration_ms);
                broadcast_text(comm_log_buf);
            }

        } else {
            ESP_LOGW(TAG, "Unknown message type '%s' from fd=%d", msg_type, fd);
        }

    } else if (ws_pkt.type == HTTPD_WS_TYPE_BINARY) {
        /* ---------- BINARY frame: audio data ---------- */
        audio_relay_forward(server, fd, buf, ws_pkt.len);

    } else if (ws_pkt.type == HTTPD_WS_TYPE_CLOSE) {
        ESP_LOGI(TAG, "WebSocket CLOSE from fd=%d", fd);
        handle_disconnect_with_roster(fd);

    } else if (ws_pkt.type == HTTPD_WS_TYPE_PING) {
        /* Respond with PONG — esp_http_server may handle this automatically */
        ESP_LOGI(TAG, "WebSocket PING from fd=%d", fd);
    }

    free(buf);
    return ESP_OK;
}

static const httpd_uri_t ws_uri = {
    .uri       = "/ws",
    .method    = HTTP_GET,
    .handler   = ws_handler,
    .user_ctx  = NULL,
    .is_websocket = true,
    .handle_ws_control_frames = true,
};

static esp_err_t http_to_https_redirect_handler(httpd_req_t *req)
{
    char target_url[600];
    /* Redirect to the secure mDNS address */
    snprintf(target_url, sizeof(target_url), "https://tower.local%s", req->uri);
    
    httpd_resp_set_status(req, "301 Moved Permanently");
    httpd_resp_set_hdr(req, "Location", target_url);
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static const httpd_uri_t redirect_uri = {
    .uri       = "/*",
    .method    = HTTP_GET,
    .handler   = http_to_https_redirect_handler,
    .user_ctx  = NULL
};

/* ====================== Server start ====================== */
httpd_handle_t web_server_start(void)
{
    httpd_ssl_config_t conf = HTTPD_SSL_CONFIG_DEFAULT();
    conf.port_secure = 443;
    conf.servercert = server_cert_pem_start;
    conf.servercert_len = server_cert_pem_end - server_cert_pem_start;
    
    ws_send_mutex = xSemaphoreCreateRecursiveMutex();
    
    conf.prvtkey_pem = server_key_pem_start;
    conf.prvtkey_len = server_key_pem_end - server_key_pem_start;
    conf.httpd.max_open_sockets = 15;
    conf.httpd.backlog_conn = 16;
    conf.httpd.lru_purge_enable = true;
    conf.httpd.close_fn = NULL;
    conf.session_tickets = false;

    ESP_LOGI(TAG, "Starting HTTPS server on port %d", conf.port_secure);
    ESP_LOGI(TAG, "Free heap at HTTPS server start: %lu bytes (largest block: %lu)",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    esp_err_t ret = httpd_ssl_start(&server, &conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTPS server: %s", esp_err_to_name(ret));
        return NULL;
    }

    httpd_register_uri_handler(server, &favicon_uri);
    httpd_register_uri_handler(server, &root_uri);
    httpd_register_uri_handler(server, &admin_uri);
    httpd_register_uri_handler(server, &export_csv_uri);
    httpd_register_uri_handler(server, &ws_uri);

    ESP_LOGI(TAG, "HTTPS server started. Endpoints:");
    ESP_LOGI(TAG, "  GET /   -> browser client");
    ESP_LOGI(TAG, "  WSS /ws -> WebSocket (control + audio)");

    /* Start a secondary, unencrypted server on port 80 to handle automatic redirects */
    httpd_handle_t redirect_server = NULL;
    httpd_config_t http_conf = HTTPD_DEFAULT_CONFIG();
    http_conf.server_port = 80;
    http_conf.ctrl_port = 32769; /* Prevent control port conflict with the HTTPS instance */
    
    ESP_LOGI(TAG, "Starting HTTP redirect server on port 80");
    if (httpd_start(&redirect_server, &http_conf) == ESP_OK) {
        httpd_register_uri_handler(redirect_server, &redirect_uri);
    } else {
        ESP_LOGW(TAG, "Could not start HTTP redirect server on port 80");
    }

    return server;
}
