/*
 * wifi_ap.c — WiFi Station (STA) mode bring-up for the ATC Tower
 *
 * BOARD-SPECIFIC: Waveshare ESP32-P4-WIFI6 Nano
 *   WiFi is handled by the onboard ESP32-C6 co-processor via SDIO.
 *   The esp_wifi_remote + esp_hosted components make this transparent:
 *   all esp_wifi_*() calls below are identical to what you'd write for
 *   a native-WiFi ESP32. Under the hood, esp_wifi_remote forwards them
 *   as RPCs over SDIO to the C6, which executes the actual radio operations.
 *
 * Changes from previous AP version:
 *   - SoftAP → STA: tower connects to your router instead of hosting its own AP
 *   - DHCP client (gets IP from router) instead of DHCP server
 *   - mDNS responder: tower is reachable at "tower.local" once connected
 *   - Reconnect retry logic on WIFI_EVENT_STA_DISCONNECTED
 */

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

// Fallbacks for missing Kconfig variables in esp_wifi_remote
#ifndef CONFIG_WIFI_RMT_STATIC_RX_BUFFER_NUM
#define CONFIG_WIFI_RMT_STATIC_RX_BUFFER_NUM 10
#define CONFIG_WIFI_RMT_DYNAMIC_RX_BUFFER_NUM 32
#define CONFIG_WIFI_RMT_TX_BUFFER_TYPE 1
#define CONFIG_WIFI_RMT_DYNAMIC_RX_MGMT_BUF 0
#define CONFIG_WIFI_RMT_ESPNOW_MAX_ENCRYPT_NUM 7
#endif

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "esp_timer.h"
#include "mdns.h"
#include "wifi_ap.h"

static const char *TAG = "WIFI_STA";

/* ---------- Connection state (written from event handler, read from main) ---------- */
static volatile bool       s_wifi_connected = false;
static volatile esp_ip4_addr_t s_assigned_ip  = {0};

/* Retry bookkeeping */
static int s_retry_count = 0;

/* ---------- mDNS initialisation ---------- */
static void mdns_setup(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_init failed: %s (tower.local will not be available)",
                 esp_err_to_name(err));
        return;
    }
    mdns_hostname_set("tower");
    mdns_instance_name_set("ATC Tower");
    /* Advertise HTTP service so mDNS browsers can discover the web UI */
    mdns_service_add(NULL, "_https", "_tcp", 443, NULL, 0);
    ESP_LOGI(TAG, "mDNS hostname: tower.local");
}

/* ---------- Event handler ---------- */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT) {
        switch (event_id) {

        case WIFI_EVENT_STA_START:
            ESP_LOGI(TAG, "STA started — connecting to \"%s\" ...", WIFI_STA_SSID);
            esp_wifi_connect();
            break;

        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *ev =
                (wifi_event_sta_disconnected_t *)event_data;
            s_wifi_connected = false;
            s_assigned_ip.addr = 0;

            if (s_retry_count < WIFI_STA_MAX_FAST_RETRIES) {
                s_retry_count++;
                ESP_LOGW(TAG, "Disconnected (reason=%d), retry %d/%d ...",
                         ev->reason, s_retry_count, WIFI_STA_MAX_FAST_RETRIES);
                esp_wifi_connect();
            } else {
                /* Slow-retry: keep trying every ~5 s via a one-shot re-kick.
                 * We do NOT give up — a brief router reboot must auto-recover. */
                ESP_LOGW(TAG, "Disconnected (reason=%d), fast retries exhausted — "
                         "continuing slow reconnect attempts ...", ev->reason);
                /* Brief delay then reconnect; vTaskDelay is safe from event task */
                vTaskDelay(pdMS_TO_TICKS(5000));
                esp_wifi_connect();
            }
            break;
        }

        case WIFI_EVENT_STA_CONNECTED:
            s_retry_count = 0; /* reset counter on association success */
            ESP_LOGI(TAG, "Associated with AP \"%s\"", WIFI_STA_SSID);
            break;

        default:
            break;
        }

    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_assigned_ip    = event->ip_info.ip;
        s_wifi_connected = true;
        s_retry_count    = 0;
        ESP_LOGI(TAG, "=========================================");
        ESP_LOGI(TAG, "  Connected to WiFi. Tower IP: " IPSTR,
                 IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "  Web UI: https://" IPSTR "/", IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "  mDNS:   https://tower.local/");
        ESP_LOGI(TAG, "=========================================");
    }
}

/* ---------- Public API ---------- */
void wifi_ap_init(void)
{
    ESP_LOGI(TAG, "Initializing WiFi STA (SSID=\"%s\")", WIFI_STA_SSID);

    /*
     * 1. Initialize the underlying TCP/IP stack and default event loop.
     *    Safe to call multiple times (idempotent after first call).
     */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /*
     * 2. Create the default STA network interface.
     *    This sets up the standard STA netif with a DHCP client.
     *    The router will assign our IP address.
     */
    esp_netif_create_default_wifi_sta();

    /*
     * 3. Initialize WiFi with default config.
     *    On ESP32-P4, esp_wifi_remote intercepts this call and initializes
     *    the SDIO transport to the C6 co-processor.
     */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /*
     * 4. Register event handlers for both WIFI_EVENT and IP_EVENT.
     */
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    /*
     * 5. Configure and start STA mode.
     */
    wifi_config_t wifi_config = {
        .sta = {
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = {
                .capable  = true,
                .required = false,
            },
        },
    };
    strncpy((char *)wifi_config.sta.ssid,     WIFI_STA_SSID, sizeof(wifi_config.sta.ssid));
    strncpy((char *)wifi_config.sta.password,  WIFI_STA_PASS, sizeof(wifi_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* 6. Start mDNS so tower is reachable at tower.local */
    mdns_setup();

    ESP_LOGI(TAG, "WiFi STA started — waiting for IP from router ...");
}

bool wifi_sta_is_connected(void)
{
    return s_wifi_connected;
}

esp_ip4_addr_t wifi_sta_get_ip(void)
{
    return s_assigned_ip;
}
