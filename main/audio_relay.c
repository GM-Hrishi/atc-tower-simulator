/*
 * audio_relay.c — Binary audio frame validation and relay/forwarding
 *
 * This is the latency-critical path: receive a binary frame, validate
 * the sender, and forward to all listeners on the same channel as fast
 * as possible. No JSON parsing, no allocation, no payload inspection.
 */

#include <string.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "audio_relay.h"
#include "tower_state.h"
#include "web_server.h"

static const char *TAG = "AUDIO_RELAY";

/* Read-only LCD amplitude tap — see audio_relay.h for documentation */
volatile uint16_t audio_relay_incoming_amplitude = 0;
volatile int64_t  audio_relay_last_rx_time_us    = 0;

void audio_relay_forward(httpd_handle_t hd, int sender_fd,
                         uint8_t *frame, size_t len)
{
    /* Minimum length check: need at least the 8-byte header */
    if (len < AUDIO_HEADER_SIZE) {
        ESP_LOGW(TAG, "Frame too short (%u bytes) from fd=%d, dropping",
                 (unsigned)len, sender_fd);
        return;
    }

    /* Parse header */
    // channel_id (byte 0) is no longer used for validation/routing
    uint8_t sender_numeric_id = frame[1];
    /* bytes 2-3: sequence_number (uint16 LE) — not used by relay, just forwarded */
    /* bytes 4-7: reserved */

    /*
     * Validate: is this sender the registered transmitter for this channel?
     * Silently drop if not (stale frame from a recently-rejected/timed-out PTT).
     */
    tower_client_t *sender_client = tower_get_client_by_fd(sender_fd);
    if (!sender_client || !sender_client->is_transmitting) {
        /* Silent drop — no error response, no log spam */
        return;
    }

    /* Update the sender's last_audio_time to prevent PTT timeout */
    tower_update_audio_timestamp(sender_numeric_id);

    /*
     * LCD amplitude tap — read-only, does not alter relay behaviour.
     * Scan the first ≤16 PCM samples (32 bytes) of the payload to find the
     * peak absolute value.  Written to volatiles polled by the LCD render loop
     * in main.c at ~100 ms cadence.
     */
    if (len > AUDIO_HEADER_SIZE + 1) {
        const int16_t *pcm = (const int16_t *)(frame + AUDIO_HEADER_SIZE);
        size_t n_samples = (len - AUDIO_HEADER_SIZE) / sizeof(int16_t);
        if (n_samples > 16) n_samples = 16;
        int16_t peak = 0;
        for (size_t i = 0; i < n_samples; i++) {
            int16_t v = pcm[i];
            if (v < 0) v = -v;
            if (v > peak) peak = v;
        }
        audio_relay_incoming_amplitude = (uint16_t)peak;
        audio_relay_last_rx_time_us    = esp_timer_get_time();
    }

    /*
     * Forward the UNMODIFIED frame to the targeted clients on the same channel.
     * No allocation needed — we reuse the received frame buffer directly.
     *
     * ---- ADPCM INSERTION POINT ----
     * If ADPCM compression is added later, the relay logic does NOT change.
     * The bytes at offset 8+ are opaque payload — whether they're raw PCM
     * or ADPCM-compressed data is irrelevant to this forwarding step.
     * Encode/decode happens at the endpoints only.
     */
    int fds[16];
    int count = tower_get_target_fds(sender_client->calling_target, sender_fd, fds, 16);
    
    for (int i = 0; i < count; i++) {
        safe_ws_send_async(hd, fds[i], HTTPD_WS_TYPE_BINARY, frame, len);
    }
}
