/*
 * tower_state.c — ATC Tower shared state management
 *
 * All client table modifications are mutex-protected. Every state change
 * triggers a STATE_UPDATE broadcast so all connected clients stay in sync.
 *
 * A periodic timer (1-second interval) checks for PTT timeouts and logs
 * a connected-client summary every 5 seconds.
 */

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "tower_state.h"
#include "web_server.h"

static const char *TAG = "TOWER_STATE";

/* ---------- Client table ---------- */
static tower_client_t clients[MAX_CLIENTS];
static SemaphoreHandle_t state_mutex;
static httpd_handle_t server_hd;      /* saved for async WS sends */
static uint8_t next_numeric_id = 1;   /* 0 is reserved */
static int next_client_num = 1;       /* for "client_N" naming */
static esp_timer_handle_t timeout_timer;
static int active_talker_fd = -2;

static tower_log_entry_t log_ring[200];
static int log_head = 0;
static int log_count = 0;

void tower_log_event(const char *event_type, const char *role_name, const char *detail)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    tower_log_entry_t *entry = &log_ring[log_head];
    entry->timestamp_us = esp_timer_get_time();
    strncpy(entry->event_type, event_type ? event_type : "", sizeof(entry->event_type)-1);
    entry->event_type[sizeof(entry->event_type)-1] = '\0';
    strncpy(entry->role_name, role_name ? role_name : "", sizeof(entry->role_name)-1);
    entry->role_name[sizeof(entry->role_name)-1] = '\0';
    strncpy(entry->detail, detail ? detail : "", sizeof(entry->detail)-1);
    entry->detail[sizeof(entry->detail)-1] = '\0';
    
    log_head = (log_head + 1) % 200;
    if (log_count < 200) log_count++;
    xSemaphoreGive(state_mutex);
}

void tower_state_get_log_csv(char *csv_buf, size_t buf_size)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    size_t pos = snprintf(csv_buf, buf_size, "timestamp_ms,event_type,role_name,detail\n");
    int start_idx = (log_count == 200) ? log_head : 0;
    for (int i = 0; i < log_count; i++) {
        int idx = (start_idx + i) % 200;
        tower_log_entry_t *e = &log_ring[idx];
        if (pos < buf_size) {
            pos += snprintf(csv_buf + pos, buf_size - pos, "%lld,%s,%s,%s\n",
                            (long long)(e->timestamp_us / 1000), e->event_type, e->role_name, e->detail);
        }
    }
    xSemaphoreGive(state_mutex);
}

bool tower_try_start_ptt(int fd)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    bool granted = false;
    if (active_talker_fd == -2 || active_talker_fd == fd) {
        active_talker_fd = fd;
        granted = true;
    }
    xSemaphoreGive(state_mutex);
    return granted;
}

void tower_stop_ptt(int fd)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    if (active_talker_fd == fd) {
        active_talker_fd = -2;
    }
    xSemaphoreGive(state_mutex);
}

const char* tower_get_active_talker_name(void)
{
    static char role[32] = {0};
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    if (active_talker_fd == -2) {
        strncpy(role, "IDLE", sizeof(role));
    } else if (active_talker_fd == -1) {
        strncpy(role, "TOWER", sizeof(role));
    } else {
        bool found = false;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].active && clients[i].fd == active_talker_fd) {
                strncpy(role, clients[i].role_name, sizeof(role));
                found = true;
                break;
            }
        }
        if (!found) strncpy(role, "UNKNOWN", sizeof(role));
    }
    xSemaphoreGive(state_mutex);
    return role;
}

/* ---------- Helper: send text to a single client ---------- */
static void send_text_to_fd(httpd_handle_t hd, int fd, const char *text)
{
    safe_ws_send_async(hd, fd, HTTPD_WS_TYPE_TEXT, (const uint8_t *)text, strlen(text));
}

/* ---------- Broadcast STATE_UPDATE ---------- */
void tower_broadcast_state_update(void)
{
    /*
     * Build JSON STATE_UPDATE. We use a stack buffer since the client table
     * is small (MAX_CLIENTS=8) and each client entry is ~120 chars max.
     * Buffer size: ~1200 bytes is generous.
     */
    char buf[1500];
    int pos = 0;
    pos += snprintf(buf + pos, sizeof(buf) - pos,
                    "{\"type\":\"STATE_UPDATE\",\"clients\":[");

    xSemaphoreTake(state_mutex, portMAX_DELAY);

    bool first = true;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].active) continue;
        if (!first) buf[pos++] = ',';
        first = false;
        pos += snprintf(buf + pos, sizeof(buf) - pos,
            "{\"client_id\":\"%s\",\"name\":\"%s\",\"role\":\"%s\","
            "\"role_name\":\"%s\",\"is_tower\":%s,\"transmitting\":%s,\"calling_target\":\"%s\"}",
            clients[i].client_id,
            clients[i].display_name,
            clients[i].role,
            clients[i].role_name,
            clients[i].is_tower ? "true" : "false",
            clients[i].is_transmitting ? "true" : "false",
            clients[i].calling_target);
    }

    /* Copy FDs while still holding the mutex */
    int fds[MAX_CLIENTS];
    int fd_count = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd != -1) {
            fds[fd_count++] = clients[i].fd;
        }
    }

    xSemaphoreGive(state_mutex);

    pos += snprintf(buf + pos, sizeof(buf) - pos, "]}");

    /* Send to all connected clients */
    for (int i = 0; i < fd_count; i++) {
        send_text_to_fd(server_hd, fds[i], buf);
    }
}

/* ---------- PTT timeout and periodic status timer ---------- */
static int tick_counter = 0;

static void timeout_timer_cb(void *arg)
{
    int64_t now = esp_timer_get_time();
    bool state_changed = false;

    xSemaphoreTake(state_mutex, portMAX_DELAY);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].active || !clients[i].is_transmitting) continue;

        int64_t elapsed_us = now - clients[i].last_audio_time;
        int64_t timeout_us = (int64_t)PTT_TIMEOUT_SEC * 1000000LL;

        if (elapsed_us > timeout_us) {
            ESP_LOGW(TAG, "PTT TIMEOUT: client=%s role_name=%s (no audio for %d sec)",
                     clients[i].client_id,
                     clients[i].role_name,
                     PTT_TIMEOUT_SEC);
            clients[i].is_transmitting = false;
            clients[i].stop_timestamp_us = now;
            state_changed = true;
        }
    }

    /* Periodic status log every ~5 seconds */
    tick_counter++;
    int active_count = 0;
    if (tick_counter >= 5) {
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].active) active_count++;
        }
        tick_counter = 0;
    }

    xSemaphoreGive(state_mutex);

    if (active_count > 0 || tick_counter == 0) {
        if (tick_counter == 0) {
            ESP_LOGI(TAG, "Connected clients: %d/%d", active_count, MAX_CLIENTS);
        }
    }

    if (state_changed) {
        tower_broadcast_state_update();
    }
}

/* ---------- Public API ---------- */

void tower_state_init(httpd_handle_t handle)
{
    server_hd = handle;
    state_mutex = xSemaphoreCreateMutex();
    configASSERT(state_mutex);

    memset(clients, 0, sizeof(clients));

    /* Claim "TOWER" for local console (fd = -1) */
    tower_state_claim_role("TOWER", -1);

    /* Create a 1-second periodic timer for PTT timeout checks */
    esp_timer_create_args_t timer_args = {
        .callback = timeout_timer_cb,
        .name = "ptt_timeout",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timeout_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(timeout_timer, 1000000)); /* 1 second */

    ESP_LOGI(TAG, "Tower state initialized (max_clients=%d, ptt_timeout=%ds)",
             MAX_CLIENTS, PTT_TIMEOUT_SEC);
}

int tower_handle_join(httpd_handle_t hd, int fd, const char *name, const char *role)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);

    /* Check if this FD is already registered (reconnect case) */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd == fd) {
            ESP_LOGW(TAG, "JOIN from already-registered fd=%d, updating", fd);
            strncpy(clients[i].display_name, name, MAX_NAME_LEN - 1);
            strncpy(clients[i].role, role, MAX_ROLE_LEN - 1);
            xSemaphoreGive(state_mutex);

            /* Send JOINED reply */
            char reply[128];
            snprintf(reply, sizeof(reply),
                     "{\"type\":\"JOINED\",\"client_id\":\"%s\",\"numeric_id\":%d}",
                     clients[i].client_id, clients[i].numeric_id);
            send_text_to_fd(hd, fd, reply);
            tower_broadcast_state_update();
            return 0;
        }
    }

    /* Find empty slot */
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        xSemaphoreGive(state_mutex);
        ESP_LOGW(TAG, "JOIN rejected: table full (max=%d)", MAX_CLIENTS);
        send_text_to_fd(hd, fd, "{\"type\":\"ERROR\",\"reason\":\"server full\"}");
        return -1;
    }

    /* Fill slot */
    tower_client_t *c = &clients[slot];
    memset(c, 0, sizeof(tower_client_t));
    c->active = true;
    c->numeric_id = next_numeric_id++;
    c->fd = fd;
    c->is_transmitting = false;
    c->role_name[0] = '\0';
    c->is_tower = false;
    c->calling_target[0] = '\0';
    c->stop_timestamp_us = 0;
    snprintf(c->client_id, MAX_CLIENT_ID_LEN, "client_%d", next_client_num++);
    strncpy(c->display_name, name, MAX_NAME_LEN - 1);
    strncpy(c->role, role, MAX_ROLE_LEN - 1);

    ESP_LOGI(TAG, "JOIN: %s (name=%s, role=%s, numeric_id=%d, fd=%d)",
             c->client_id, c->display_name, c->role, c->numeric_id, fd);

    xSemaphoreGive(state_mutex);

    /* Send JOINED reply */
    char reply[128];
    snprintf(reply, sizeof(reply),
             "{\"type\":\"JOINED\",\"client_id\":\"%s\",\"numeric_id\":%d}",
             c->client_id, c->numeric_id);
    send_text_to_fd(hd, fd, reply);

    tower_broadcast_state_update();
    return 0;
}


void tower_handle_disconnect(int fd)
{
    tower_state_release_role(fd);

    xSemaphoreTake(state_mutex, portMAX_DELAY);
    bool broadcast = false;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd == fd) {
            ESP_LOGI(TAG, "DISCONNECT: %s (name=%s, fd=%d)",
                     clients[i].client_id, clients[i].display_name, fd);
            clients[i].active = false;
            broadcast = true;
            break;
        }
    }
    xSemaphoreGive(state_mutex);

    if (broadcast) {
        tower_broadcast_state_update();
    }
}

tower_client_t *tower_get_client_by_fd(int fd)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd == fd) return &clients[i];
    }
    return NULL;
}


void tower_update_audio_timestamp(uint8_t numeric_id)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].numeric_id == numeric_id) {
            clients[i].last_audio_time = esp_timer_get_time();
            break;
        }
    }

    xSemaphoreGive(state_mutex);
}



int tower_get_all_client_fds(int *fds, int max_fds)
{
    int count = 0;
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd >= 0) {
            if (count < max_fds) {
                fds[count++] = clients[i].fd;
            }
        }
    }
    xSemaphoreGive(state_mutex);
    return count;
}

int tower_get_target_fds(const char *calling_target, int exclude_fd, int *fds_out, int max_fds)
{
    if (!calling_target || calling_target[0] == '\0') {
        return 0; // Fail closed
    }
    
    bool is_all = (strcmp(calling_target, "ALL") == 0);
    int count = 0;
    
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd >= 0 && clients[i].fd != exclude_fd) {
            if (is_all || strcmp(calling_target, clients[i].role_name) == 0) {
                if (count < max_fds) {
                    fds_out[count++] = clients[i].fd;
                }
            }
        }
    }
    xSemaphoreGive(state_mutex);
    return count;
}

int tower_get_connected_count(void)
{
    int count = 0;
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active) count++;
    }
    xSemaphoreGive(state_mutex);
    return count;
}


bool tower_get_ptt_active(void)
{
    bool active = false;
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].is_transmitting) {
            active = true;
            break;
        }
    }
    xSemaphoreGive(state_mutex);
    return active;
}

bool tower_state_claim_role(const char *role_name, int fd)
{
    bool allowed = false;
    if (strcmp(role_name, "TOWER") == 0) {
        if (fd == -1) allowed = true;
    } else if (strcmp(role_name, "DEVICE_2") == 0 ||
               strcmp(role_name, "DEVICE_3") == 0 ||
               strcmp(role_name, "DEVICE_4") == 0) {
        allowed = true;
    } else if (strncmp(role_name, "GUEST_", 6) == 0) {
        allowed = true;
    } else if (strncmp(role_name, "ADMIN_", 6) == 0) {
        allowed = true;
    }

    if (!allowed) {
        ESP_LOGW(TAG, "CLAIM_ROLE rejected: invalid or unauthorized role '%s'", role_name);
        return false;
    }

    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && strcmp(clients[i].role_name, role_name) == 0) {
            if (clients[i].fd != fd) {
                xSemaphoreGive(state_mutex);
                return false; /* Role already taken by someone else */
            }
        }
    }
    
    tower_client_t *c = NULL;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd == fd) {
            c = &clients[i];
            break;
        }
    }
    
    if (!c) {
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!clients[i].active) {
                c = &clients[i];
                memset(c, 0, sizeof(tower_client_t));
                c->active = true;
                c->fd = fd;
                c->connect_time_us = esp_timer_get_time();
                if (fd == -1) {
                    c->numeric_id = 0; /* reserved */
                    strncpy(c->client_id, "local_console", MAX_CLIENT_ID_LEN - 1);
                    strncpy(c->display_name, "Tower Console", MAX_NAME_LEN - 1);
                    strncpy(c->role, "controller", MAX_ROLE_LEN - 1);
                } else {
                    c->numeric_id = next_numeric_id++;
                    snprintf(c->client_id, MAX_CLIENT_ID_LEN, "client_%d", next_client_num++);
                    strncpy(c->display_name, "Anonymous", MAX_NAME_LEN - 1);
                    strncpy(c->role, "pilot", MAX_ROLE_LEN - 1);
                }
                break;
            }
        }
    }
    
    if (c) {
        strncpy(c->role_name, role_name, sizeof(c->role_name) - 1);
        c->role_name[sizeof(c->role_name) - 1] = '\0';
        c->is_tower = (strcmp(role_name, "TOWER") == 0);
        ESP_LOGI(TAG, "CLAIM_ROLE: fd=%d claimed %s", fd, role_name);
    }
    xSemaphoreGive(state_mutex);
    return (c != NULL);
}

void tower_state_release_role(int fd)
{
    char captured_role[16] = {0};
    bool was_transmitting = false;

    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd == fd) {
            ESP_LOGI(TAG, "RELEASE_ROLE: fd=%d released %s", fd, clients[i].role_name);
            was_transmitting = clients[i].is_transmitting;
            if (was_transmitting) {
                strncpy(captured_role, clients[i].role_name, sizeof(captured_role) - 1);
            }
            clients[i].role_name[0] = '\0';
            clients[i].is_tower = false;
            clients[i].is_transmitting = false;
            clients[i].calling_target[0] = '\0';
            break;
        }
    }
    
    int fds[MAX_CLIENTS];
    int fd_count = 0;
    if (was_transmitting) {
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].active && clients[i].fd != -1) {
                fds[fd_count++] = clients[i].fd;
            }
        }
    }
    xSemaphoreGive(state_mutex);

    if (was_transmitting) {
        char buf[256];
        snprintf(buf, sizeof(buf), "{\"type\":\"transmit_stop\",\"by\":\"%s\"}", captured_role);
        for (int i = 0; i < fd_count; i++) {
            send_text_to_fd(server_hd, fds[i], buf);
        }
    }
}

void tower_state_get_roster(char roster_json_buf[], size_t buf_size)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    size_t pos = 0;
    pos += snprintf(roster_json_buf + pos, buf_size - pos, "[");
    bool first = true;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].role_name[0] != '\0') {
            if (!first) pos += snprintf(roster_json_buf + pos, buf_size - pos, ",");
            first = false;
            pos += snprintf(roster_json_buf + pos, buf_size - pos, "{\"role\":\"%s\",\"online\":true,\"connected_us\":%lld}", clients[i].role_name, (long long)clients[i].connect_time_us);
        }
    }
    snprintf(roster_json_buf + pos, buf_size - pos, "]");
    xSemaphoreGive(state_mutex);
}

bool tower_state_try_start_transmit(int fd, const char *calling_target)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].is_transmitting) {
            xSemaphoreGive(state_mutex);
            return false; /* Channel busy */
        }
    }
    
    bool success = false;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd == fd) {
            clients[i].is_transmitting = true;
            strncpy(clients[i].calling_target, calling_target ? calling_target : "", sizeof(clients[i].calling_target) - 1);
            clients[i].calling_target[sizeof(clients[i].calling_target) - 1] = '\0';
            clients[i].last_audio_time = esp_timer_get_time();
            ESP_LOGI(TAG, "PTT_START: fd=%d role=%s target=%s", fd, clients[i].role_name, clients[i].calling_target);
            success = true;
            break;
        }
    }
    xSemaphoreGive(state_mutex);
    return success;
}

void tower_state_stop_transmit(int fd)
{
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].fd == fd && clients[i].is_transmitting) {
            clients[i].is_transmitting = false;
            clients[i].stop_timestamp_us = esp_timer_get_time();
            ESP_LOGI(TAG, "PTT_END: fd=%d role=%s", fd, clients[i].role_name);
            break;
        }
    }
    xSemaphoreGive(state_mutex);
}

const char* tower_state_get_tower_calling_target(void)
{
    static char target_copy[16] = "";
    bool found = false;
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].is_tower) {
            if (clients[i].is_transmitting) {
                strncpy(target_copy, clients[i].calling_target, sizeof(target_copy));
                found = true;
            } else {
                int64_t now = esp_timer_get_time();
                if ((now - clients[i].stop_timestamp_us) < 2000000LL) {
                    strncpy(target_copy, clients[i].calling_target, sizeof(target_copy));
                    found = true;
                }
            }
            break;
        }
    }
    xSemaphoreGive(state_mutex);
    if (!found) {
        target_copy[0] = '\0';
    }
    return target_copy;
}

bool tower_state_is_channel_busy(void)
{
    bool busy = false;
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].is_transmitting) {
            busy = true;
            break;
        }
    }
    xSemaphoreGive(state_mutex);
    return busy;
}

/* ---------- Local PTT state (tower console, serial 'p' key) ---------- */
static bool local_ptt_active = false;

bool tower_set_local_ptt(bool active)
{
    if (active) {
        if (!tower_state_try_start_transmit(-1, "ALL")) {
            ESP_LOGW(TAG, "Local PTT rejected: channel is busy");
            return false;
        }
    } else {
        tower_state_stop_transmit(-1);
    }
    local_ptt_active = active;
    return true;
}

bool tower_get_local_ptt(void)
{
    return local_ptt_active;
}

httpd_handle_t tower_state_get_server_handle(void)
{
    return server_hd;
}
