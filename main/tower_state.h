/*
 * tower_state.h — Shared client table, channel state, and ATC protocol handlers
 *
 * This module manages the authoritative "who's online, on what channel, and who's
 * transmitting" state for the tower. All modifications go through functions here
 * (protected by a mutex), and every state change triggers a STATE_UPDATE broadcast
 * to all connected WebSocket clients.  
 */

#ifndef TOWER_STATE_H
#define TOWER_STATE_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_http_server.h"



/* ---------- Limits ---------- */
#define MAX_CLIENTS             8
#define MAX_NAME_LEN            32
#define MAX_CLIENT_ID_LEN       16
#define MAX_ROLE_LEN            16

/*
 * PTT timeout: if a client sends PTT_START but no audio frames and no PTT_END
 * arrive within this many seconds, the tower automatically clears that channel's
 * transmitter state (prevents a stuck button / dropped connection from permanently
 * locking a channel).
 */
#define PTT_TIMEOUT_SEC         8

/* ---------- Client info structure ---------- */
typedef struct {
    bool     active;                        /* slot in use? */
    char     client_id[MAX_CLIENT_ID_LEN];  /* "client_N" */
    uint8_t  numeric_id;                    /* compact uint8 for binary frame header */
    char     display_name[MAX_NAME_LEN];    /* user-provided name */
    char     role[MAX_ROLE_LEN];            /* "pilot" or "controller" */
    char     role_name[16];                 /* "TOWER" or a flight number string like "101" */
    bool     is_tower;                      /* true for the single tower role, false for flights */
    bool     is_transmitting;               /* currently holding PTT? */
    char     calling_target[16];            /* empty string, "TOWER", a flight number, or "ALL" */
    int64_t  connect_time_us;               /* esp_timer_get_time() at claim time, for admin roster "connected since" display */
    int64_t  stop_timestamp_us;             /* set when transmit stops, used for the 2s delayed-clear */
    int      fd;                            /* WebSocket file descriptor */
    int64_t  last_audio_time;               /* esp_timer_get_time() of last audio frame */
} tower_client_t;

/*
 * tower_state_init() — Initialize the client table, mutex, and PTT timeout timer.
 * Must be called before web_server_start().
 */
void tower_state_init(httpd_handle_t server_handle);

/*
 * tower_handle_join() — Process a JOIN message from a new client.
 * Assigns client_id and numeric_id, stores name/role, sends JOINED reply,
 * broadcasts STATE_UPDATE to all.
 * Returns 0 on success, -1 if table full.
 */
int tower_handle_join(httpd_handle_t hd, int fd, const char *name, const char *role);

/*
 * tower_handle_disconnect() — Remove a client from the table.
 * Clears PTT if they were transmitting, broadcasts STATE_UPDATE.
 */
void tower_handle_disconnect(int fd);

bool tower_state_claim_role(const char *role_name, int fd);
void tower_state_release_role(int fd);
void tower_state_get_roster(char roster_json_buf[], size_t buf_size);
bool tower_state_try_start_transmit(int fd, const char *calling_target);
void tower_state_stop_transmit(int fd);
const char* tower_state_get_tower_calling_target(void);
bool tower_state_is_channel_busy(void);

bool tower_try_start_ptt(int fd);
void tower_stop_ptt(int fd);
const char* tower_get_active_talker_name(void);

/* ---------- Event Log (Ring Buffer) ---------- */
typedef struct {
    int64_t timestamp_us;
    char event_type[16];
    char role_name[16];
    char detail[32];
} tower_log_entry_t;

void tower_log_event(const char *event_type, const char *role_name, const char *detail);
void tower_state_get_log_csv(char *csv_buf, size_t buf_size);

/*
 * tower_broadcast_state_update() — Build and send a STATE_UPDATE JSON message
 * to ALL connected WebSocket clients.
 */
void tower_broadcast_state_update(void);

/*
 * tower_get_client_by_fd() — Look up a client by their WebSocket FD.
 * Returns pointer to the client entry, or NULL if not found.
 * NOTE: Caller must hold the mutex or accept a potential race for read-only access.
 */
tower_client_t *tower_get_client_by_fd(int fd);

/*
 * tower_update_audio_timestamp() — Update the last_audio_time for a transmitting
 * client (called on each valid audio frame to reset the PTT timeout).
 */
void tower_update_audio_timestamp(uint8_t numeric_id);

/*
 * tower_get_connected_count() — Return the number of currently active clients.
 */
int tower_get_connected_count(void);
int tower_get_all_client_fds(int *fds, int max_fds);

/*
 * tower_get_target_fds() — Given a calling_target string, return the fds
 * that should receive audio from a transmitter calling that target.
 *   - "ALL": all active clients except exclude_fd
 *   - a specific role_name (e.g. "TOWER", "GUEST_1"): only the client
 *     whose role_name matches, if online
 *   - empty/unrecognized: return 0 fds (fail closed, don't broadcast by default)
 * Returns the number of fds written into fds_out.
 */
int tower_get_target_fds(const char *calling_target, int exclude_fd, int *fds_out, int max_fds);

/*
 * tower_get_ptt_active() — Return true if any client is currently transmitting
 * on any channel, false otherwise.
 */
bool tower_get_ptt_active(void);

/*
 * tower_set_local_ptt() / tower_get_local_ptt() — Track the tower console's
 * own PTT state (toggled via serial 'p' key). This is separate from the
 * WebSocket client PTT tracked by tower_get_ptt_active().
 * Single writer (main loop), no mutex needed.
 */
bool tower_set_local_ptt(bool active);
bool tower_get_local_ptt(void);

httpd_handle_t tower_state_get_server_handle(void);

#endif /* TOWER_STATE_H */
