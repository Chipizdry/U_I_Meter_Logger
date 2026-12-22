


#include "event_log.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <inttypes.h>

static const char *TAG = "EVT";

#define EVT_FLUSH_PERIOD_MS       (10 * 60 * 1000)   
#define EVT_MIN_COMMIT_GAP_SEC    15                 
#define EVT_DEDUP_WINDOW_SEC      300                
#define EVT_FLUSH_MIN_FREE_HEAP   6000               

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t seq_counter;
    uint16_t boot_counter;
    uint16_t flushed_seq;
    uint32_t last_seen_uptime;
    uint16_t _pad;
} evt_meta_t;

static evt_rec_t        s_ring[EVT_LOG_RING_SIZE];
static size_t           s_head;
static size_t           s_count;
static uint16_t         s_seq_counter;
static uint16_t         s_boot_id;
static uint16_t         s_flushed_seq;
static uint32_t         s_last_commit_sec;
static SemaphoreHandle_t s_mutex;
static bool             s_ready;

static volatile uint32_t s_last_ws_rx_sec;
static volatile uint32_t s_last_backend_sec;
static volatile uint32_t s_last_heartbeat_sec;
static uint32_t s_last_seen_uptime;
static uint32_t s_last_saved_uptime;

static inline uint32_t now_sec(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000ULL);
}

const char *evt_type_str(evt_type_t t)
{
    switch (t) {
        case EVT_BOOT: return "BOOT";
        case EVT_WDT_REBOOT: return "WDT_REBOOT";
        case EVT_PANIC: return "PANIC";
        case EVT_BROWNOUT: return "BROWNOUT";
        case EVT_FACTORY_RESET: return "FACTORY_RESET";
        case EVT_SW_RESET: return "SW_RESET";
        case EVT_WS_CONNECTED: return "WS_CONNECTED";
        case EVT_WS_DISCONNECTED: return "WS_DISCONNECTED";
        case EVT_WS_ERROR: return "WS_ERROR";
        case EVT_WS_SOFT_RESTART: return "WS_SOFT_RESTART";
        case EVT_WS_STUCK: return "WS_STUCK";
        case EVT_WS_AUTH_OK: return "WS_AUTH_OK";
        case EVT_WS_AUTH_FAIL: return "WS_AUTH_FAIL";
        case EVT_BACKEND_SILENT: return "BACKEND_SILENT";
        case EVT_HEARTBEAT_LOST: return "HEARTBEAT_LOST";
        case EVT_ETH_UP:            return "ETH_UP";
        case EVT_ETH_DOWN: return "ETH_DOWN";
        case EVT_WIFI_UP: return "WIFI_UP";
        case EVT_WIFI_DOWN: return "WIFI_DOWN";
        case EVT_NET_READY: return "NET_READY";
        case EVT_NET_LOST: return "NET_LOST";
        case EVT_DEF_NETIF_LOST: return "DEF_NETIF_LOST";
        case EVT_FAILOVER_SWITCH: return "FAILOVER_SWITCH";
        case EVT_HEAP_LOW: return "HEAP_LOW";
        case EVT_HEAP_CRITICAL: return "HEAP_CRITICAL";
        case EVT_SNTP_SYNCED: return "SNTP_SYNCED";
        case EVT_OTA_START:          return "OTA_START";
        case EVT_OTA_DONE:           return "OTA_DONE";
        case EVT_OTA_FAIL:           return "OTA_FAIL";
        case EVT_WS_DNS_FAIL:        return "WS_DNS_FAIL";
        case EVT_WS_DNS_RECOVERED:   return "WS_DNS_RECOVERED";
        case EVT_WS_INIT_FAIL:       return "WS_INIT_FAIL";
        case EVT_WS_START_FAIL:      return "WS_START_FAIL";
        case EVT_WS_TLS_ERROR:       return "WS_TLS_ERROR";
        case EVT_WS_CERT_ERROR:      return "WS_CERT_ERROR";
        case EVT_WS_SOCKET_ERROR:    return "WS_SOCKET_ERROR";
        case EVT_WS_CONNECT_TIMEOUT: return "WS_CONNECT_TIMEOUT";
        case EVT_WS_REMOTE_CLOSE:    return "WS_REMOTE_CLOSE";
        case EVT_WS_LOCAL_CLOSE:     return "WS_LOCAL_CLOSE";
        case EVT_WS_SEND_FAIL:       return "WS_SEND_FAIL";
        case EVT_WS_RX_OVERFLOW:     return "WS_RX_OVERFLOW";
        case EVT_WS_RECONNECT_START: return "WS_RECONNECT_START";
        case EVT_WS_RECONNECT_FAIL:  return "WS_RECONNECT_FAIL";
        case EVT_WS_RECONNECT_OK:    return "WS_RECONNECT_OK";
        case EVT_WS_IDLE_TIMEOUT:    return "WS_IDLE_TIMEOUT";
        case EVT_WS_CLOSE_UNKNOWN:   return "WS_CLOSE_UNKNOWN";
        default: return "?";
    }
}

const char *evt_reset_reason_str(uint8_t r)
{
    switch (r) {
        case ESP_RST_POWERON: return "POWERON";
        case ESP_RST_EXT: return "EXT";
        case ESP_RST_SW: return "SW";
        case ESP_RST_PANIC: return "PANIC";
        case ESP_RST_INT_WDT: return "INT_WDT";
        case ESP_RST_TASK_WDT: return "TASK_WDT";
        case ESP_RST_WDT: return "WDT";
        case ESP_RST_BROWNOUT: return "BROWNOUT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        default: return "?";
    }
}

static void meta_load(evt_meta_t *m)
{
    memset(m, 0, sizeof(*m));
    nvs_handle_t h;
    if (nvs_open(EVT_LOG_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t sz = sizeof(*m);
    nvs_get_blob(h, "meta", m, &sz);
    nvs_close(h);
    if (m->magic != EVT_LOG_MAGIC) memset(m, 0, sizeof(*m));
}

static void meta_save_locked(void)
{
    nvs_handle_t h;
    if (nvs_open(EVT_LOG_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    evt_meta_t m = {
        .magic            = EVT_LOG_MAGIC,
        .version          = 4, // <-- Версия 4
        .seq_counter      = s_seq_counter,
        .boot_counter     = s_boot_id,
        .flushed_seq      = s_flushed_seq,
        .last_seen_uptime = s_last_seen_uptime
    };
    nvs_set_blob(h, "meta", &m, sizeof(m));
    nvs_commit(h);
    nvs_close(h);
}

static void load_ring_from_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(EVT_LOG_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    for (size_t i = 0; i < EVT_LOG_RING_SIZE; i++) {
        char key[8];
        snprintf(key, sizeof(key), "e%u", (unsigned)i);
        size_t sz = sizeof(evt_rec_t);
        nvs_get_blob(h, key, &s_ring[i], &sz);
    }
    nvs_close(h);
}

static void flush_dirty_locked(void)
{
    uint32_t now_up = now_sec();
    if (now_up > s_last_seen_uptime) {
        s_last_seen_uptime = now_up;
    }

    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < EVT_FLUSH_MIN_FREE_HEAP) {
        ESP_LOGW(TAG, "flush skip: heap too low");
        return;
    }

    nvs_handle_t h;
    if (nvs_open(EVT_LOG_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "flush: NVS open failed");
        return;
    }

    size_t written = 0;
    uint16_t new_flushed = s_flushed_seq;
    for (size_t i = 0; i < s_count; i++) {
        size_t idx = (s_head + EVT_LOG_RING_SIZE - s_count + i) % EVT_LOG_RING_SIZE;
        evt_rec_t *r = &s_ring[idx];
        if (r->seq == 0) continue;
        if ((int16_t)(r->seq - s_flushed_seq) <= 0) continue;
        char key[8];
        snprintf(key, sizeof(key), "e%u", (unsigned)idx);
        if (nvs_set_blob(h, key, r, sizeof(*r)) != ESP_OK) continue;
        if (r->seq > new_flushed) new_flushed = r->seq;
        written++;
    }

    bool meta_dirty = (written > 0) || (s_last_seen_uptime != s_last_saved_uptime);
    if (meta_dirty) {
        evt_meta_t m = {
            .magic            = EVT_LOG_MAGIC,
            .version          = 4, // <-- Версия 4
            .seq_counter      = s_seq_counter,
            .boot_counter     = s_boot_id,
            .flushed_seq      = new_flushed,
            .last_seen_uptime = s_last_seen_uptime
        };
        nvs_set_blob(h, "meta", &m, sizeof(m));
        nvs_commit(h);
        if (written > 0) s_flushed_seq = new_flushed;
        s_last_saved_uptime = s_last_seen_uptime;
    }
    nvs_close(h);
}

static bool type_should_dedup(evt_type_t t)
{
    switch (t) {
        case EVT_WS_DISCONNECTED:
        case EVT_WS_ERROR:
        case EVT_ETH_DOWN:
        case EVT_WIFI_DOWN:
        case EVT_HEAP_LOW:
        case EVT_NET_LOST:
        case EVT_DEF_NETIF_LOST:
            return true;
        default:
            return false;
    }
}

static bool type_is_critical(evt_type_t t)
{
    switch (t) {
        case EVT_BOOT:
        case EVT_WDT_REBOOT:
        case EVT_PANIC:
        case EVT_BROWNOUT:
        case EVT_FACTORY_RESET:
        case EVT_OTA_DONE:
            return true;
        default:
            return false;
    }
}

static bool try_dedup_locked(evt_type_t type, uint8_t reason)
{
    if (!type_should_dedup(type)) return false;
    if (s_count == 0) return false;

    size_t last_idx = (s_head + EVT_LOG_RING_SIZE - 1) % EVT_LOG_RING_SIZE;
    evt_rec_t *last = &s_ring[last_idx];
    if (last->seq == 0) return false;
    if (last->type != (uint8_t)type) return false;
    if (last->reason != reason) return false;
    if (now_sec() - last->uptime_sec >= EVT_DEDUP_WINDOW_SEC) return false;

    if (last->p1 < 0xFFFFFFFF) last->p1++; // <-- 32-битный инкремент

    uint32_t now_up = now_sec();
    if (now_up > s_last_seen_uptime) s_last_seen_uptime = now_up;

    return true;
}

static void maybe_flush_critical_locked(evt_type_t type)
{
    if (!type_is_critical(type)) return;
    uint32_t now = now_sec();
    if (s_last_commit_sec && (now - s_last_commit_sec) < EVT_MIN_COMMIT_GAP_SEC) {
        return;
    }
    s_last_commit_sec = now;
    flush_dirty_locked();
}

static void evt_flush_task(void *arg)
{
    ESP_LOGI(TAG, "flush task started (period=%d ms)", EVT_FLUSH_PERIOD_MS);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(EVT_FLUSH_PERIOD_MS));
        evt_log_flush();
    }
}

esp_err_t evt_log_init(void)
{
    if (s_ready) return ESP_OK;
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_FAIL;

    evt_meta_t m;
    meta_load(&m);

    // Если версия схемы не совпадает (например, старые данные), стираем всё (чистый старт)
    if (m.magic == EVT_LOG_MAGIC && m.version != 4) {
        nvs_handle_t h;
        if (nvs_open(EVT_LOG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_all(h); nvs_commit(h); nvs_close(h);
        }
        ESP_LOGW(TAG, "evt_log: schema version mismatch (v%u != v4), erasing for clean start", (unsigned)m.version);
        memset(&m, 0, sizeof(m));
    }

    s_seq_counter      = m.seq_counter;
    s_boot_id          = m.boot_counter + 1;
    s_flushed_seq      = m.flushed_seq;
    s_last_seen_uptime = m.last_seen_uptime;     
    s_last_saved_uptime = m.last_seen_uptime;
    load_ring_from_nvs();

    if (s_seq_counter > 0) {
        s_count = (s_seq_counter > EVT_LOG_RING_SIZE) ? EVT_LOG_RING_SIZE : s_seq_counter;
        s_head  = s_seq_counter % EVT_LOG_RING_SIZE;
    }

    s_ready = true;
    meta_save_locked();

    bool boot_loop = false;
    if (m.boot_counter > 0 && s_last_seen_uptime < 15) {
        boot_loop = true;
        ESP_LOGW(TAG, "BOOT-LOOP: previous session lived only %us",
                 (unsigned)s_last_seen_uptime);
    }

    esp_reset_reason_t rr = esp_reset_reason();
    uint16_t heap_kb = (uint16_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);

    if (!boot_loop) {
        evt_log(EVT_BOOT, (uint8_t)rr, heap_kb);
    } else {
        if (s_count > 0) {
            size_t li = (s_head + EVT_LOG_RING_SIZE - 1) % EVT_LOG_RING_SIZE;
            evt_rec_t *last = &s_ring[li];
            if (last->type == EVT_BOOT && last->p1 < 0xFFFFFFFF) {
                last->p1++;
                if ((int16_t)(last->seq - s_flushed_seq) <= 0) {
                    s_flushed_seq = last->seq - 1;
                }
            }
        }
    }

    ESP_LOGW(TAG, "boot #%u reset=%s heap=%ukB prev_seen_uptime=%us%s",
             s_boot_id, evt_reset_reason_str((uint8_t)rr), heap_kb,
             (unsigned)m.last_seen_uptime, boot_loop ? "  [BOOT-LOOP]" : "");

    evt_log_dump();
    xTaskCreate(evt_flush_task, "evt_flush", 3072, NULL, 3, NULL);
    return ESP_OK;
}

void evt_log(evt_type_t type, uint8_t reason, uint32_t p1)
{
    evt_log2(type, reason, p1, 0);
}

void evt_log2(evt_type_t type, uint8_t reason, uint32_t p1, uint32_t p2)
{
    if (!s_ready) return;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE) return;

    if (try_dedup_locked(type, reason)) {
        maybe_flush_critical_locked(type);
        xSemaphoreGive(s_mutex);
        return;
    }

    evt_rec_t r = {0};
    r.uptime_sec = now_sec();
    time_t t = time(NULL);
    r.epoch_sec  = (t > 1600000000) ? (uint32_t)t : 0;
    r.seq        = ++s_seq_counter;
    r.boot_id    = s_boot_id;
    r.type       = (uint8_t)type;
    r.reason     = reason;
    r.p1         = p1;
    r.p2         = p2;

    if (r.uptime_sec > s_last_seen_uptime) s_last_seen_uptime = r.uptime_sec;
    s_ring[s_head] = r;
    s_head = (s_head + 1) % EVT_LOG_RING_SIZE;
    if (s_count < EVT_LOG_RING_SIZE) s_count++;

    maybe_flush_critical_locked(type);
    xSemaphoreGive(s_mutex);
}

void evt_log_flush(void)
{
    if (!s_ready) return;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return;
    flush_dirty_locked();
    xSemaphoreGive(s_mutex);
}

size_t evt_log_read(evt_rec_t *out, size_t max_count, uint16_t since_seq)
{
    if (!s_ready || !out || !max_count) return 0;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE) return 0;

    size_t n = 0;
    for (size_t i = 0; i < s_count && n < max_count; i++) {
        size_t idx = (s_head + EVT_LOG_RING_SIZE - 1 - i) % EVT_LOG_RING_SIZE;
        evt_rec_t *r = &s_ring[idx];
        if (r->seq == 0) continue;
        if (since_seq && (int16_t)(r->seq - since_seq) <= 0) continue;
        out[n++] = *r;
    }
    xSemaphoreGive(s_mutex);
    return n;
}

void evt_log_dump(void)
{
    evt_rec_t snap[EVT_LOG_RING_SIZE];
    size_t n = evt_log_read(snap, EVT_LOG_RING_SIZE, 0);
    ESP_LOGW(TAG, "=== EVENT LOG (%u records, boot=%u) ===",
             (unsigned)n, s_boot_id);
    for (size_t i = 0; i < n; i++) {
        evt_rec_t *r = &snap[i];
        ESP_LOGW(TAG, "#%u boot=%u up=%lus ep=%lu %s(rs=%u) p1=%"PRIu32" p2=%"PRIu32,
                 r->seq, r->boot_id, (unsigned long)r->uptime_sec,
                 (unsigned long)r->epoch_sec,
                 evt_type_str((evt_type_t)r->type),
                 r->reason, r->p1, r->p2);
    }
    ESP_LOGW(TAG, "=== /EVENT LOG ===");
}

char *evt_log_to_json(size_t max_count)
{
    if (!s_ready) return NULL;
    if (max_count == 0 || max_count > EVT_LOG_RING_SIZE) max_count = EVT_LOG_RING_SIZE;

    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 8000) {
        ESP_LOGW(TAG, "evt_log_to_json: heap low");
        return NULL;
    }

    evt_rec_t *snap = malloc(EVT_LOG_RING_SIZE * sizeof(evt_rec_t));
    if (!snap) return NULL;
    size_t n = evt_log_read(snap, max_count, 0);

    size_t cap = 128 + n * 160;
    char *buf = malloc(cap);
    if (!buf) { free(snap); return NULL; }

    size_t pos = 0;
    pos += snprintf(buf + pos, cap - pos,
                    "{\"command_type\":\"event_log\",\"boot_id\":%u,"
                    "\"count\":%u,\"events\":[",
                    s_boot_id, (unsigned)n);
    for (size_t i = 0; i < n; i++) {
        evt_rec_t *r = &snap[i];
        if (i) buf[pos++] = ',';
        pos += snprintf(buf + pos, cap - pos,
            "{\"seq\":%u,\"boot\":%u,\"up\":%lu,\"ep\":%lu,"
            "\"type\":\"%s\",\"reason\":%u,\"p1\":%"PRIu32",\"p2\":%"PRIu32"}",
            r->seq, r->boot_id, (unsigned long)r->uptime_sec,
            (unsigned long)r->epoch_sec, evt_type_str((evt_type_t)r->type),
            r->reason, r->p1, r->p2);
        if (pos > cap - 200) break;
    }
    pos += snprintf(buf + pos, cap - pos, "]}");
    free(snap);
    return buf;
}

void evt_mark_ws_rx(void)          { s_last_ws_rx_sec     = now_sec(); }
void evt_mark_backend_request(void){ s_last_backend_sec   = now_sec(); s_last_ws_rx_sec = now_sec(); }
void evt_mark_heartbeat(void)     { s_last_heartbeat_sec = now_sec(); s_last_ws_rx_sec = now_sec(); }

uint32_t evt_sec_since_ws_rx(void)
{
    uint32_t last = s_last_ws_rx_sec;
    return last ? (now_sec() - last) : UINT32_MAX;
}
uint32_t evt_sec_since_backend_request(void)
{
    uint32_t last = s_last_backend_sec;
    return last ? (now_sec() - last) : UINT32_MAX;
}
uint32_t evt_sec_since_heartbeat(void)
{
    uint32_t last = s_last_heartbeat_sec;
    return last ? (now_sec() - last) : UINT32_MAX;
}

uint16_t evt_boot_id(void) { return s_boot_id; }


