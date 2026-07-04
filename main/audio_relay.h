/*
 * audio_relay.h — Binary audio frame validation and relay/forwarding
 *
 * This module handles the latency-critical audio path:
 *   1. Receive binary WebSocket frame from a transmitting client
 *   2. Validate that the sender is the registered transmitter for the channel
 *   3. Forward the UNMODIFIED frame to all other clients on the same channel
 *
 * The relay is encoding-agnostic: it forwards raw bytes without parsing the
 * audio payload. This means swapping in ADPCM (or any other codec) later
 * only requires changes at the encode/decode endpoints (browser JS and
 * future ESP32 student-board client), NOT here.
 */

#ifndef AUDIO_RELAY_H
#define AUDIO_RELAY_H

#include <stdint.h>
#include <stddef.h>
#include "esp_http_server.h"

/*
 * Audio binary frame header format (8 bytes):
 *
 *   byte 0:     channel_id (uint8)
 *   byte 1:     sender_numeric_id (uint8 — tower-assigned compact ID)
 *   bytes 2-3:  sequence_number (uint16, little-endian)
 *   bytes 4-7:  reserved (zero for now)
 *   bytes 8+:   audio payload (raw 16-bit PCM, 8000 Hz, mono)
 *
 * ---- ADPCM INSERTION POINT ----
 * When adding ADPCM or another codec in the future:
 *   - ENCODE: at the sending endpoint (browser JS or ESP32 client) BEFORE
 *     constructing the binary frame. Compressed bytes go into bytes 8+.
 *   - DECODE: at the receiving endpoint AFTER extracting bytes 8+ from the
 *     received frame.
 *   - This relay module does NOT need to change — it forwards bytes 8+
 *     as opaque payload regardless of encoding.
 */
#define AUDIO_HEADER_SIZE  8

/*
 * audio_relay_forward() — Validate and relay a binary audio frame.
 *
 * Called by the WebSocket binary frame handler. Does:
 *   1. Parse the 8-byte header to extract channel_id and sender_numeric_id
 *   2. Validate sender is the registered transmitter (via tower_state)
 *   3. Update the sender's last_audio_time (resets PTT timeout)
 *   4. Forward the entire frame (header + payload, unmodified) to all
 *      other clients on the same channel
 *
 * If validation fails, the frame is silently dropped (no error response,
 * since stale frames from a recently-rejected/timed-out PTT shouldn't
 * generate error spam).
 *
 * Parameters:
 *   hd        — HTTP server handle (for httpd_ws_send_frame_async)
 *   sender_fd — WebSocket FD of the sending client
 *   frame     — pointer to the complete binary frame (header + payload)
 *   len       — total length in bytes (must be >= AUDIO_HEADER_SIZE)
 */
void audio_relay_forward(httpd_handle_t hd, int sender_fd,
                         uint8_t *frame, size_t len);

/*
 * Read-only LCD amplitude tap — updated inside audio_relay_forward() each time
 * a valid incoming frame passes validation. These are volatile scalars; the LCD
 * render loop in main.c polls them at ~100 ms cadence. The relay logic itself
 * is not altered.
 *
 * audio_relay_incoming_amplitude — peak absolute PCM sample from the most recent
 *   forwarded frame (first ≤16 samples of payload), range 0–32767.
 *
 * audio_relay_last_rx_time_us — esp_timer_get_time() value at the moment the
 *   last frame was received and validated. Used to detect stale / idle state.
 */
extern volatile uint16_t audio_relay_incoming_amplitude;
extern volatile int64_t  audio_relay_last_rx_time_us;

#endif /* AUDIO_RELAY_H */
