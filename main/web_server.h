/*
 * web_server.h — HTTP server + WebSocket endpoint for the ATC Tower
 *
 * Serves:
 *   GET /  — self-contained HTML browser client (embedded in firmware)
 *   /ws    — WebSocket for control messages (text/JSON) and audio relay (binary)
 */

#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include "esp_http_server.h"

/*
 * web_server_start() — Start the HTTP server on port 80.
 *
 * Must be called AFTER wifi_ap_init() (so the network interface is up) and
 * AFTER tower_state_init() has been called to set up the client table.
 *
 * Returns the httpd_handle_t for use by tower_state_init().
 */
httpd_handle_t web_server_start(void);

esp_err_t safe_ws_send_async(httpd_handle_t hd, int fd, httpd_ws_type_t type, const uint8_t *payload, size_t len);

#endif /* WEB_SERVER_H */
