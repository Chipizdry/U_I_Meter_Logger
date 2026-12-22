





#include "websocket_client.h"
#include "esp_websocket_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_sntp.h"
#include "esp_https_ota.h"
#include "lwip/netdb.h"
#include "driver/uart.h"
#include "cJSON.h"
#include "esp_tls.h"
#include <errno.h>


#include "websocket_events.h"
#include "nvs_settings.h"
#include "rs485_master.h"
#include "network_state.h"
#include "ws_server.h"
#include "gpio_manager.h"
#include "web_server.h"
#include "event_log.h"
#include "ota_pull.h"

 TickType_t last_ws_event_tick = 0; // последняя активность WebSocket

static const TickType_t WS_TIMEOUT_TICKS = pdMS_TO_TICKS(20000); // 20 секунд
// переменные для авторизации
 char ws_email[48];
 char ws_password[48];
 char ws_node_name[64];
 char ws_session_id[128] = {0};
 char ws_session_token[32] = {0};

static bool ws_reconnect_in_progress = false;

// Состояние диагностики WebSocket
static bool s_dns_was_failed = false;
static bool s_ws_local_stop_requested = false;
static bool s_ws_was_connected = false;

// Контроль первоначального подключения
static bool s_ws_connect_pending = false;
static TickType_t s_ws_connect_start_tick = 0;

// Таймаут установления соединения — 30 секунд
static const TickType_t WS_CONNECT_TIMEOUT_TICKS =
    pdMS_TO_TICKS(30000);



extern bool test_account_active;// из ws_server.c 
extern void ws_broadcast(const char *text);
extern httpd_handle_t server;

extern esp_err_t rs485_master_send(const uint8_t *data, size_t len);
// Встроенный сертификат (объявляется линковщиком)
extern const uint8_t ca_cert_pem_start[] asm("_binary_ca_cert_pem_start");
extern const uint8_t ca_cert_pem_end[]   asm("_binary_ca_cert_pem_end");

int hex_to_bytes(const char *in, uint8_t *out, int max_len);
void bytes_to_hex(const uint8_t *data, int len, char *out, int out_size);
void get_time_iso(char *buf, size_t len);

static const char *TAG = "websocket_client";
 esp_websocket_client_handle_t client = NULL;

bool ws_connected = false;
static bool ws_reconnect_enabled = true;
static int reconnect_fail_count = 0;
static int reconnect_delay_sec = 5;        // начальная задержка 5 сек
static const int MAX_RECONNECT_DELAY_SEC = 120;   // максимум 2 минуты
static const int MAX_DNS_ERRORS = 10;               // после 10 DNS-ошибок отключаем реконнект

char cloud_status_msg[32] = "Idle";   // статус по умолчанию
char ws_rx_buf[512];
static int ws_rx_len = 0;
static bool s_sntp_logged = false;

void websocket_reconnect_task(void *pvParameters);

void websocket_disable_reconnect(void)
{
    ws_reconnect_enabled = false;
    ws_reconnect_in_progress = false;
}

void websocket_enable_reconnect(void)
{
    ws_reconnect_enabled = true;
}

bool websocket_is_reconnect_enabled(void)
{
    return ws_reconnect_enabled;
}

// =====================================================================
// ДЕТАЛИЗАЦИЯ ОШИБОК
// =====================================================================

static bool can_resolve_host(const char *host)
{
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM
    };

    struct addrinfo *res = NULL;

    int err = getaddrinfo(host, NULL, &hints, &res);

    if (err == 0) {
        freeaddrinfo(res);

        // Регистрируем восстановление только после ошибки DNS
        if (s_dns_was_failed) {
            evt_log2(EVT_WS_DNS_RECOVERED, 0, 0, 0);
            ESP_LOGI(TAG, "DNS recovered");
            s_dns_was_failed = false;
        }

        return true;
    }

    ESP_LOGE(TAG, "DNS error: code=%d", err);
    evt_log2( EVT_WS_DNS_FAIL, 0,(uint32_t)err,(uint32_t)reconnect_fail_count);
    s_dns_was_failed = true;
    return false;
}

static const char* ws_get_error_desc(int tls_stack_err, int sock_errno) {
    switch (tls_stack_err) {
        case -0x004C: return "MBEDTLS_ERR_SSL_TIMEOUT (TLS Timeout)";
        case -0x7000: return "MBEDTLS_ERR_SSL_WANT_READ";
        case -0x7100: return "MBEDTLS_ERR_SSL_WANT_WRITE";
        case -0x7280: return "MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE (Server closed connection)";
        case -0x7780: return "MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE (Handshake error)";
        case -0x7F80: return "MBEDTLS_ERR_SSL_PEER_VERIFY_FAILED (Cert verify failed)";
        default: break;
    }

    switch (sock_errno) {
        case ECONNREFUSED: return "ECONNREFUSED (Server refused)";
        case ETIMEDOUT:    return "ETIMEDOUT (Connection timeout)";
        case ENETUNREACH:  return "ENETUNREACH (Network unreachable)";
        case EHOSTUNREACH: return "EHOSTUNREACH (Host unreachable)";
        case ECONNRESET:   return "ECONNRESET (Connection reset by peer)";
        case EPIPE:        return "EPIPE (Write to closed socket)";
        default: break;
    }
    return "UNKNOWN_ERROR";
}

// =====================================================================


void websocket_reconnect_task(void *pvParameters)
{
    const TickType_t base_delay_ticks = pdMS_TO_TICKS(5000); // для проверки флага

    for (;;)
    {
        if (!ws_reconnect_enabled) {
            vTaskDelay(base_delay_ticks);
            continue;
        }

        bool need_reconnect = false;

if (!ws_connected) {

    // Клиент уже запущен, ожидаем WEBSOCKET_EVENT_CONNECTED.
    if (client != NULL && s_ws_connect_pending) {

        TickType_t now = xTaskGetTickCount();
        TickType_t elapsed_ticks = now - s_ws_connect_start_tick;

        // Пока 30 секунд не прошли — ничего не делаем.
        if (elapsed_ticks >= WS_CONNECT_TIMEOUT_TICKS) {
            uint32_t elapsed_sec =(uint32_t)(elapsed_ticks / configTICK_RATE_HZ);
            ESP_LOGW(TAG,"WS connection timeout: %lu sec",(unsigned long)elapsed_sec);
            evt_log2(EVT_WS_CONNECT_TIMEOUT,0,elapsed_sec,30);
            // Прекращаем ожидание.
            // Ниже задача остановит старого клиента и запустит новый.
            s_ws_connect_pending = false;
            s_ws_connect_start_tick = 0;
            need_reconnect = true;
        }

    } else {

        // Клиента нет либо он уже отключился.
        // Можно запускать новую попытку.
        need_reconnect = true;
    }

} else {

    // Соединение установлено — контролируем активность.
    TickType_t now = xTaskGetTickCount();

    if ((now - last_ws_event_tick) > WS_TIMEOUT_TICKS) {
        uint32_t idle_sec =(uint32_t)((now - last_ws_event_tick) /configTICK_RATE_HZ);
        ESP_LOGW(TAG,"No WS activity for %lu seconds, forcing reconnect",(unsigned long)idle_sec);
        evt_log2(EVT_WS_IDLE_TIMEOUT,0,idle_sec,20);
        need_reconnect = true;
    }
}


        // ===== ПРОВЕРКА ГОТОВНОСТИ СЕТИ =====
        if (need_reconnect && !network_is_ready()) {
            ESP_LOGI(TAG, "WS reconnect postponed: network is not ready");
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (need_reconnect && !ws_reconnect_in_progress) {
            ws_reconnect_in_progress = true;

            // Останавливаем и уничтожаем старый клиент, если есть
            if (client) {
                evt_log2(EVT_WS_LOCAL_CLOSE, 0, 0, 0);
                s_ws_local_stop_requested = true;
                s_ws_connect_pending = false;
                s_ws_connect_start_tick = 0;
                esp_websocket_client_stop(client);
                vTaskDelay(pdMS_TO_TICKS(100));
                esp_websocket_client_destroy(client);
                client = NULL;
                ws_connected = false;
            }

              evt_log2(EVT_WS_RECONNECT_START,0,(uint32_t)reconnect_fail_count,(uint32_t)reconnect_delay_sec);

            // Проверяем, можно ли резолвить хост (извлечём хост из URI)
            // Для простоты – проверяем фиксированный домен (или можно парсить из sys.ws_server)
            if (!can_resolve_host("dev.monitoring.cor-int.com")) {
                ESP_LOGE(TAG, "❌ Cannot resolve host, postponing reconnect");
                reconnect_fail_count++;
                evt_log2( EVT_WS_RECONNECT_FAIL, 1, (uint32_t)reconnect_fail_count,(uint32_t)reconnect_delay_sec);
                if (reconnect_fail_count >= MAX_DNS_ERRORS) {
                    ESP_LOGE(TAG, "Too many DNS errors, disabling reconnect");
                    evt_log2(EVT_WS_RECONNECT_FAIL,2,(uint32_t)reconnect_fail_count,(uint32_t)MAX_DNS_ERRORS);
                    websocket_disable_reconnect();
                    ws_reconnect_in_progress = false;
                    break;  // выходим из задачи (или можно просто ждать вечно)
                }
                // Увеличиваем задержку
                reconnect_delay_sec = (reconnect_delay_sec * 2 < MAX_RECONNECT_DELAY_SEC) ? reconnect_delay_sec * 2 : MAX_RECONNECT_DELAY_SEC;
                ESP_LOGI(TAG, "Next reconnect attempt in %d seconds", reconnect_delay_sec);
                vTaskDelay(pdMS_TO_TICKS(reconnect_delay_sec * 1000));
                ws_reconnect_in_progress = false;
                continue;
            }

            // Сброс счётчика ошибок при успешном резолвинге
            reconnect_fail_count = 0;

            const char *email_to_use = test_account_active ? ws_email : user_cfg.account_login;
            const char *pass_to_use  = test_account_active ? ws_password : user_cfg.account_password;
            const char *node_name_use  = test_account_active ? ws_node_name : user_cfg.node_name;
            const char *token = fs_session.session_token;

            esp_err_t ok = websocket_client_start(user_cfg.serial, email_to_use, token, pass_to_use, node_name_use);
            if (ok == ESP_OK) {
                ESP_LOGI(TAG, "Reconnect started");
                reconnect_delay_sec = 5; // сбрасываем задержку при успехе
            } else {
                ESP_LOGE(TAG, "Reconnect failed: %s", esp_err_to_name(ok));
                reconnect_fail_count++;
                evt_log2( EVT_WS_RECONNECT_FAIL,3,(uint32_t)ok,(uint32_t)reconnect_fail_count);
                // Увеличиваем задержку
                reconnect_delay_sec = (reconnect_delay_sec * 2 < MAX_RECONNECT_DELAY_SEC) ? reconnect_delay_sec * 2 : MAX_RECONNECT_DELAY_SEC;
                ESP_LOGI(TAG, "Next reconnect attempt in %d seconds", reconnect_delay_sec);
                vTaskDelay(pdMS_TO_TICKS(reconnect_delay_sec * 1000));
                ws_reconnect_in_progress = false;
                continue;
            }

            ws_reconnect_in_progress = false;
        }

        // Ждём перед следующей проверкой (но не блокируем надолго, чтобы отреагировать на изменения)
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

static void websocket_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id)
    {
        case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "✅ Connecting to WebSocket server...");
           evt_log(EVT_WS_CONNECTED, 0, 0);

    if (s_ws_was_connected) {
        evt_log2(EVT_WS_RECONNECT_OK, 0,
                 (uint32_t)reconnect_fail_count, 0);
    } else {
        s_ws_was_connected = true;
    }

    s_ws_connect_pending = false;
    s_ws_connect_start_tick = 0;
    s_ws_local_stop_requested = false;

    last_ws_event_tick = xTaskGetTickCount();

    ws_connected = true;

    if (strlen(ws_email) > 0 &&
        (strlen(ws_password) > 0 || strlen(ws_session_token) > 0)) {

        char auth_msg[320];

        snprintf(auth_msg, sizeof(auth_msg),
                 "{\"email\":\"%s\", \"token\":\"%s\", "
                 "\"password\":\"%s\", \"node_name\":\"%s\"}",
                 ws_email, ws_session_token,
                 ws_password, ws_node_name);

        int ret = esp_websocket_client_send_text(
                      client, auth_msg, strlen(auth_msg), 1000);

        if (ret < 0) {
            ESP_LOGE(TAG, "Auth send failed: %d", ret);
            evt_log2(EVT_WS_SEND_FAIL, 2,
                     (uint32_t)ret, (uint32_t)strlen(auth_msg));
        } else {
            ESP_LOGI(TAG, "Auth message sent");
        }
    }

    ws_broadcast("{\"cloud_status\":\"connected\"}");
    ws_reconnect_in_progress = false;
    break;

        case WEBSOCKET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "⚠️ WebSocket disconnected!");
             evt_log(EVT_WS_DISCONNECTED, 0, 0);

            if (!s_ws_local_stop_requested) {
                evt_log2(EVT_WS_CLOSE_UNKNOWN, 0,0,0);
            }

            s_ws_local_stop_requested = false;
            ws_connected = false;
            s_ws_connect_pending = false;
            s_ws_connect_start_tick = 0;
            gpio_set_net_led(false);
            ws_broadcast("{\"cloud_status\":\"disconnected\"}");
        break;

        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGE(TAG, "❌ WebSocket error!");
            
            if (data) {
                esp_websocket_error_codes_t *eh = &data->error_handle;
                
                int esp_tls_err = eh->esp_tls_last_esp_err;
                int tls_stack_err = eh->esp_tls_stack_err;
                int sock_errno = eh->esp_transport_sock_errno;
                int cert_flags = eh->esp_tls_cert_verify_flags;

                // Общая ошибка TLS
                if (tls_stack_err != 0) {
                    evt_log2(EVT_WS_TLS_ERROR,0,(uint32_t)tls_stack_err,(uint32_t)esp_tls_err);
                }
                // Ошибка проверки сертификата
                if (cert_flags != 0) {
                    evt_log2(EVT_WS_CERT_ERROR, 0,(uint32_t)cert_flags,(uint32_t)esp_tls_err);
                }
                // Ошибка TCP-сокета
                if (sock_errno != 0) {
                    evt_log2(EVT_WS_SOCKET_ERROR,0,(uint32_t)sock_errno,(uint32_t)esp_tls_err);
                }

                ESP_LOGE(TAG, "--------------------------------------------------");
                ESP_LOGE(TAG, "WS_ERROR Details:");
                ESP_LOGE(TAG, "  esp_tls_last_esp_err : %s (0x%x)", esp_err_to_name(esp_tls_err), esp_tls_err);
                ESP_LOGE(TAG, "  esp_tls_stack_err    : 0x%04X", tls_stack_err);
                ESP_LOGE(TAG, "  socket errno         : %d", sock_errno);
                ESP_LOGE(TAG, "  Reason               : %s", ws_get_error_desc(tls_stack_err, sock_errno));
                
                if (cert_flags != 0) {
                    ESP_LOGE(TAG, "  cert_verify_flags    : 0x%x (Certificate Error!)", cert_flags);
                }
                ESP_LOGE(TAG, "--------------------------------------------------");

                // Записываем ошибку: p1 = tls_stack_err, p2 = sock_errno
               // evt_log2(EVT_WS_ERROR, (uint8_t)(esp_tls_err & 0xFF), (uint32_t)tls_stack_err, (uint32_t)sock_errno);
            } else {
                evt_log(EVT_WS_ERROR, 0, 0);
            }
            
            ws_connected = false;
            gpio_set_net_led(false);
            ws_broadcast("{\"cloud_status\":\"error\"}");
        break;

        case WEBSOCKET_EVENT_DATA:
            last_ws_event_tick = xTaskGetTickCount();
            evt_mark_ws_rx();   
            if (!data->data_ptr || data->data_len <= 0) return;

            if (data->op_code == 2)  {
                evt_mark_heartbeat(); 
                ESP_LOGI(TAG, "💓 Heartbeat/Binary received, len=%d", data->data_len);
                ESP_LOG_BUFFER_HEX(TAG, data->data_ptr, data->data_len);
                break;  
            }

            if (data->op_code == 1) {
                if (ws_rx_len + data->data_len < sizeof(ws_rx_buf) - 1) {
                    memcpy(ws_rx_buf + ws_rx_len, data->data_ptr, data->data_len);
                    ws_rx_len += data->data_len;
                    ws_rx_buf[ws_rx_len] = 0;
                } else {
                    ESP_LOGW(TAG, "⚠️ WS buffer overflow, discarding data");
                    evt_log2(EVT_WS_RX_OVERFLOW,0,(uint32_t)(ws_rx_len + data->data_len),(uint32_t)sizeof(ws_rx_buf));
                    ws_rx_len = 0;
                    ws_rx_buf[0] = 0;
                    break;
                }

                if (!data->fin) return;

                ESP_LOGI(TAG, "📝 WS Text: %s", ws_rx_buf);

                 if (strcmp(ws_rx_buf, "ping") == 0) {
                    evt_mark_heartbeat();
                    ESP_LOGI(TAG, "Ping received → sending Pong");

                    if (client && esp_websocket_client_is_connected(client)) {
                        esp_websocket_client_send_text(client, "pong", 4, 1000 / portTICK_PERIOD_MS);
                    }

                    ws_rx_len = 0;
                    ws_rx_buf[0] = 0;
                    return;
                }

                log_heap_full("BEFORE websocket_process_message");
                websocket_process_message(ws_rx_buf);
                vTaskDelay(pdMS_TO_TICKS(50));
                log_heap_full("AFTER websocket_process_message");
                ws_rx_len = 0;
                ws_rx_buf[0] = 0;
            }
        break;  
    }
}



esp_err_t websocket_client_start(const char *session_id, const char *email, const char *session_token, const char *password , const char *node_name)
{
    if (client) {
        ESP_LOGW(TAG, "WebSocket client already started");
        return ESP_OK;
    }   

    strlcpy(ws_email, email, sizeof(ws_email));
    strlcpy(ws_password, password, sizeof(ws_password));
    strlcpy(ws_node_name, node_name, sizeof(ws_node_name));
    strlcpy(ws_session_id, session_id, sizeof(ws_session_id));
    strlcpy(ws_session_token, session_token, sizeof(ws_session_token));

    char uri[384];
   
    snprintf(uri, sizeof(uri), "%s%s", sys.ws_server, session_id);

    esp_websocket_client_config_t websocket_cfg = {
        .uri = uri,
        .cert_pem = (const char *)ca_cert_pem_start,
        .reconnect_timeout_ms = 90000,
        .network_timeout_ms = 10000,
        .skip_cert_common_name_check = false,
        .task_stack = 7168,
    };

    client = esp_websocket_client_init(&websocket_cfg);

        if (!client) {
            ESP_LOGE(TAG, "Failed to create WebSocket client");
            evt_log2(EVT_WS_INIT_FAIL, 0,(uint32_t)ESP_FAIL,0);
            return ESP_FAIL;
        }

    ESP_ERROR_CHECK(
        esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, websocket_event_handler, NULL)
    );

    /*
    esp_err_t err = esp_websocket_client_start(client);
    if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to start WebSocket client: %s",esp_err_to_name(err));
            evt_log2(EVT_WS_START_FAIL,0,(uint32_t)err,0);
            esp_websocket_client_destroy(client);
            client = NULL;
            ws_connected = false;
            return err;
        }  
            */

        // Запоминаем момент запуска клиента.
        // С этого момента начинается ожидание WEBSOCKET_EVENT_CONNECTED.
        s_ws_connect_start_tick = xTaskGetTickCount();
        s_ws_connect_pending = true;

        esp_err_t err = esp_websocket_client_start(client);

        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to start WebSocket client: %s",
                    esp_err_to_name(err));

            evt_log2(EVT_WS_START_FAIL, 0, (uint32_t)err, 0);

            s_ws_connect_pending = false;
            s_ws_connect_start_tick = 0;

            esp_websocket_client_destroy(client);
            client = NULL;
            ws_connected = false;

            return err;
        }



    ESP_LOGI(TAG, "🚀 WebSocket client started: %s", uri);

    return ESP_OK;
}


/*
esp_err_t websocket_client_send(const char *message)
{
    if (client && esp_websocket_client_is_connected(client)) {
        esp_websocket_client_send_text(client, message, strlen(message), portMAX_DELAY);
        ESP_LOGI(TAG, "Sent message: %s", message);
        return ESP_OK;
    } else {
        ESP_LOGW(TAG, "WebSocket not connected, can't send message");
        return ESP_FAIL;
    }
}

*/

esp_err_t websocket_client_send(const char *message)
{
    size_t len = strlen(message);

    if (client && esp_websocket_client_is_connected(client)) {

        int ret = esp_websocket_client_send_text(client,message,len,portMAX_DELAY);

        if (ret < 0) {
            ESP_LOGE(TAG, "WebSocket send failed: %d", ret);
            evt_log2(EVT_WS_SEND_FAIL,0,(uint32_t)ret,(uint32_t)len);
            return ESP_FAIL;
        }

        ESP_LOGI(TAG, "Sent message, len=%u", (unsigned)len);
        return ESP_OK;

    } else {
        ESP_LOGW(TAG, "WebSocket not connected, can't send message");
        evt_log2(EVT_WS_SEND_FAIL,1,(uint32_t)ESP_FAIL,(uint32_t)len);
        return ESP_FAIL;
    }
}



void websocket_client_stop(void)
{
    if (client) {
        evt_log2(EVT_WS_LOCAL_CLOSE, 0, 0, 0);
        s_ws_local_stop_requested = true;
        s_ws_connect_pending = false;
        s_ws_connect_start_tick = 0;
        gpio_set_net_led(false);
        esp_websocket_client_stop(client);
        esp_websocket_client_destroy(client);
        client = NULL;
        ESP_LOGI(TAG, "WebSocket client stopped");
    }
}


static void sntp_sync_cb(struct timeval *tv)
{
    if (s_sntp_logged) return;
    s_sntp_logged = true;
    evt_log(EVT_SNTP_SYNCED, 0, 0);
    ESP_LOGI("SNTP", "Time synced (cb): epoch=%lu", (unsigned long)tv->tv_sec);
}

void initialize_sntp(void)
{
    ESP_LOGI("SNTP", "Init SNTP");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);   
    esp_sntp_init();

    time_t now;
    struct tm timeinfo = { 0 };
    const int max_wait_sec = 30;

    for (int i = 0; i < max_wait_sec; i++) {
        time(&now);
        localtime_r(&now, &timeinfo);
        if (timeinfo.tm_year >= (2020 - 1900)) {
            ESP_LOGI("TIME", "✅ SNTP synced: %s", asctime(&timeinfo));

            if (!s_sntp_logged) {                           
                s_sntp_logged = true;
                evt_log(EVT_SNTP_SYNCED, 0, 0);
            }
            return;
        }
        ESP_LOGI("SNTP", "Waiting for time... (%d/%d)", i + 1, max_wait_sec);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    ESP_LOGW("TIME", "❌ SNTP sync timeout, continuing with default time");
}

int hex_to_bytes(const char *in, uint8_t *out, int max_len)
{
    int len = strlen(in);
    if (len % 2 != 0) return -1;

    int out_len = len / 2;
    if (out_len > max_len) return -1;

    for (int i = 0; i < out_len; i++) {
        sscanf(in + 2*i, "%2hhx", &out[i]);
    }
    return out_len;
}



 void bytes_to_hex(const uint8_t *data, int len, char *out, int out_size)
{
    int pos = 0;
    for (int i = 0; i < len; i++) {
        pos += snprintf(out + pos, out_size - pos, "%02X", data[i]);
    }
}



bool websocket_send_text(const char *msg)
{
    if (!ws_connected || !client) {
        ESP_LOGW(TAG, "⚠️ WebSocket not connected, drop message");
        return false;
    }


      /* TLS-запись требует ~4437 байт непрерывного блока.
     * Порог 6000 — запас на заголовки WS + запись record-заголовка. */
    size_t largest = heap_caps_get_largest_free_block(
                         MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (largest < 6000) {
        ESP_LOGW(TAG, "skip WS send: largest=%u < 6000", (unsigned)largest);
        return false;
    }


    esp_err_t ret = websocket_client_send( msg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Send failed: %s", esp_err_to_name(ret));
        return false;
    }

    return true;
}


void websocket_restart(const char *email, const char *session_token, const char *password, const char *node_name)
{
    ESP_LOGW(TAG, "🔄 Restarting WebSocket client with new credentials...");

     ws_reconnect_in_progress = true;
    // Обновляем глобальные переменные
    strncpy(ws_email, email, sizeof(ws_email)-1);
    strncpy(ws_session_token, session_token, sizeof(ws_session_token)-1);
    strncpy(ws_password, password, sizeof(ws_password)-1);
    strncpy(ws_node_name, node_name, sizeof(ws_node_name)-1);

    // Останавливаем клиент, если запущен
    if (client) {
        evt_log2(EVT_WS_LOCAL_CLOSE, 0, 0, 0);
        s_ws_local_stop_requested = true;
        s_ws_connect_pending = false;
        s_ws_connect_start_tick = 0;
        esp_websocket_client_stop(client);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_websocket_client_destroy(client);
        client = NULL;
    }
    ws_connected = false;
    

    // Стартуем заново
    esp_err_t ok = websocket_client_start(user_cfg.serial, ws_email, ws_session_token, ws_password, user_cfg.node_name);

    if (ok == ESP_OK) {
        ESP_LOGI(TAG, "✅ WebSocket restarted successfully");
    } else {
        ESP_LOGE(TAG, "❌ WebSocket restart failed: %s", esp_err_to_name(ok));
    }
   //  ws_reconnect_in_progress = false;
}

bool cloud_is_authenticated(void)
{
    return (strcmp(cloud_status_msg, "authenticated") == 0 );
}

void get_time_iso(char *buf, size_t len)
{
    time_t now;
    struct tm timeinfo;

    time(&now);
    localtime_r(&now, &timeinfo);

    strftime(buf, len, "%Y-%m-%dT%H:%M:%S", &timeinfo);
}