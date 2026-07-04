
/*
 * wifi_ap.h — WiFi Station (STA) mode for the ATC Tower
 *
 * ============================================================================
 * HOW TO CHANGE THE WIFI SSID / PASSWORD:
 *   Edit the two #defines below (WIFI_STA_SSID and WIFI_STA_PASS), then
 * rebuild. The tower connects to your router (infrastructure STA mode) and
 * receives an IP address via DHCP. The assigned IP is logged to serial on
 * connect and shown on the LCD HOME screen.
 *
 * mDNS hostname: "tower"
 *   Once connected, the tower is also reachable at http://tower.local/
 * ============================================================================
 *
 * BOARD-SPECIFIC NOTE (Waveshare ESP32-P4-WIFI6 Nano):
 *   The ESP32-P4 has NO native WiFi. WiFi is provided by an onboard ESP32-C6
 *   co-processor connected via SDIO. The `esp_wifi_remote` + `esp_hosted`
 *   components transparently forward all esp_wifi_*() API calls to the C6.
 *   From the application code's perspective, this is identical to using WiFi
 *   on a native-WiFi ESP32 chip — the transport layer is invisible.
 *
 *   Prerequisites:
 *     - The C6 must be flashed with esp_hosted slave firmware (Waveshare boards
 *       ship with this pre-loaded).
 *     - idf_component.yml must include espressif/esp_hosted and
 *       espressif/esp_wifi_remote dependencies.
 *     - ESP-Hosted config (Component config → ESP-Hosted config in menuconfig)
 *       must have SDIO transport selected (default for this board).
 */

#ifndef WIFI_AP_H
#define WIFI_AP_H

#include "esp_netif.h"
#include <stdbool.h>

/* ---- Router credentials ---- */
/* REQUIRED EDIT: Replace the two placeholder values below with your own   */
/* router SSID and password, then rebuild and flash. These are the only    */
/* values you need to change in the source code to get the tower running.  */
#define WIFI_STA_SSID "__ATC_WIFI_SSID__"
#define WIFI_STA_PASS "__ATC_WIFI_PASSWORD__"

/* Maximum fast reconnect attempts before slowing down */
#define WIFI_STA_MAX_FAST_RETRIES 10

/*
 * wifi_ap_init() — Initialize WiFi in STA mode and start connection.
 *
 * Must be called AFTER nvs_flash_init() and before web_server_start().
 * Sets up:
 *   - esp_netif (STA network interface, DHCP client)
 *   - esp_wifi in STA mode with the SSID/password above
 *   - mDNS responder with hostname "tower" (reachable at tower.local)
 *   - Event handlers for connect/disconnect/got-IP with reconnect retry logic
 *
 * Note: Connection is asynchronous. Poll wifi_sta_is_connected() to check
 * status. The LCD draw_home() function uses this to show "CONNECTING" until
 * the IP is assigned.
 */
void wifi_ap_init(void);

/*
 * wifi_sta_is_connected() — Returns true if the tower is currently associated
 * to the router AND has a valid IP address assigned.
 */
bool wifi_sta_is_connected(void);

/*
 * wifi_sta_get_ip() — Returns the currently assigned IP info.
 * Valid only when wifi_sta_is_connected() returns true.
 * Returns an esp_ip4_addr_t (use IPSTR / IP2STR macros to format).
 */
esp_ip4_addr_t wifi_sta_get_ip(void);

#endif /* WIFI_AP_H */
