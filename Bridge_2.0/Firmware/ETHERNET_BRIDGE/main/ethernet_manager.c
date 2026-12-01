

#include "ethernet_manager.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_eth.h"
#include "esp_netif.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"

#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"
#include "esp_eth_mac.h"
#include "esp_mac.h"
#include "esp_efuse.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/ip.h"
#include "lwip/raw.h"
#include "lwip/netif.h"

#include "nvs_settings.h"
#include "network_state.h"
#include "gpio_manager.h"
#include "event_log.h"

#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include <math.h>
#include <stdio.h>

static const char *TAG = "ethernet_manager";

extern esp_netif_t *eth_netif;

int g_eth_speed_mbps = 0;

float g_eth_rx_kbps = 0;
float g_eth_tx_kbps = 0;

static uint64_t g_tx_bytes = 0;
static uint64_t g_rx_bytes = 0;

static uint64_t last_rx = 0;
static uint64_t last_tx = 0;

static int64_t last_time = 0;

#define ETH_SMOOTH_ALPHA 0.2f
#define ETH_NOISE_KBPS   1.0f

// =====================================================
// W5500 SPI CONFIGURATION (LilyGO T-Connect-Pro v1.1)
// =====================================================

#define W5500_SPI_HOST       SPI2_HOST
#define W5500_PIN_INT        14//9
#define W5500_PIN_CS         10
#define W5500_PIN_MOSI       11
#define W5500_PIN_SCLK       12
#define W5500_PIN_MISO       13
#define W5500_PIN_RST        15//48

#define W5500_SPI_CLOCK_HZ   (25 * 1000 * 1000)   // 10 МГц для надёжности

static esp_eth_handle_t s_eth_handle = NULL;
static esp_netif_t *s_eth_netif = NULL;
static bool s_spi_bus_initialized = false;
static bool s_connected = false;

// =====================================================
// FORWARD DECLARATIONS
// =====================================================

static void update_eth_traffic(void);
static void ethernet_traffic_task(void *pvParameters);
void ethernet_start_traffic_monitoring(void);

static esp_err_t eth_input_hook(esp_eth_handle_t hdl,
                                uint8_t *buffer,
                                uint32_t length,
                                void *priv);
static err_t eth_tx_hook(struct netif *netif, struct pbuf *p);
static err_t (*s_orig_linkoutput)(struct netif *netif, struct pbuf *p) = NULL;

esp_netif_t *ethernet_get_netif(void)
{
    return s_eth_netif;
}

// =====================================================
// RX HOOK
// =====================================================

static esp_err_t eth_input_hook(esp_eth_handle_t hdl,
                                uint8_t *buffer,
                                uint32_t length,
                                void *priv)
{
    (void)hdl;
    if (length > 0 && length < 1600) {
        g_rx_bytes += length;
    }

    return esp_netif_receive((esp_netif_t *)priv, buffer, length, NULL);
}

// =====================================================
// TX HOOK
// =====================================================

static err_t eth_tx_hook(struct netif *netif, struct pbuf *p)
{
    if (p && p->tot_len > 0) {
        g_tx_bytes += p->tot_len;
    }
    return s_orig_linkoutput(netif, p);
}

// =====================================================
// PRINT TRAFFIC
// =====================================================

void print_traffic(void)
{
    printf("RX bytes: %llu\n", (unsigned long long)g_rx_bytes);
    printf("TX bytes: %llu\n", (unsigned long long)g_tx_bytes);
}

// =====================================================
// LINK SPEED
// =====================================================

static void update_eth_link_speed(void)
{
    if (!s_eth_handle)
        return;

    eth_speed_t speed;
    if (esp_eth_ioctl(s_eth_handle, ETH_CMD_G_SPEED, &speed) == ESP_OK) {
        switch (speed) {
        case ETH_SPEED_10M:
            g_eth_speed_mbps = 10;
            break;
        case ETH_SPEED_100M:
            g_eth_speed_mbps = 100;
            break;
        default:
            g_eth_speed_mbps = 0;
            break;
        }
    }
}

// =====================================================
// TRAFFIC TASK
// =====================================================

static void ethernet_traffic_task(void *pvParameters)
{
    (void)pvParameters;
    while (1) {
        update_eth_traffic();
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

// =====================================================
// UPDATE TRAFFIC
// =====================================================

static void update_eth_traffic(void)
{
    int64_t now = esp_timer_get_time() / 1000;

    if (last_time == 0) {
        last_rx = g_rx_bytes;
        last_tx = g_tx_bytes;
        last_time = now;
        return;
    }

    int64_t dt = now - last_time;
    if (dt < 1000)
        return;

    uint64_t rx_diff = g_rx_bytes - last_rx;
    uint64_t tx_diff = g_tx_bytes - last_tx;

    float sec = dt / 1000.0f;

    float rx_kbps = (rx_diff * 8.0f) / sec / 1000.0f;
    float tx_kbps = (tx_diff * 8.0f) / sec / 1000.0f;

    if (rx_kbps < ETH_NOISE_KBPS) rx_kbps = 0;
    if (tx_kbps < ETH_NOISE_KBPS) tx_kbps = 0;

    g_eth_rx_kbps = g_eth_rx_kbps * (1.0f - ETH_SMOOTH_ALPHA) + rx_kbps * ETH_SMOOTH_ALPHA;
    g_eth_tx_kbps = g_eth_tx_kbps * (1.0f - ETH_SMOOTH_ALPHA) + tx_kbps * ETH_SMOOTH_ALPHA;

    last_rx = g_rx_bytes;
    last_tx = g_tx_bytes;
    last_time = now;

    ESP_LOGI(TAG, "ETH: RX=%.2f kbps TX=%.2f kbps", g_eth_rx_kbps, g_eth_tx_kbps);

    network_notify_ws();
}

// =====================================================
// EVENT HANDLERS
// =====================================================

static void eth_event_handler(void *arg,
                              esp_event_base_t event_base,
                              int32_t event_id,
                              void *event_data)
{
    (void)arg; (void)event_base; (void)event_data;

    switch (event_id) {
    case ETHERNET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Ethernet Link Up");
        evt_log(EVT_ETH_UP, 0, 0);
        s_connected = true;
        update_eth_link_speed();
        break;

    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "Ethernet Link Down");
        evt_log(EVT_ETH_DOWN, 0, 0);
        s_connected = false;
        network_set_ethernet_state(NET_STATE_ETHERNET_DOWN);
        break;

    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "Ethernet Started");
        network_set_ethernet_state(NET_STATE_ETHERNET_CONNECTING);
        break;

    case ETHERNET_EVENT_STOP:
        ESP_LOGI(TAG, "Ethernet Stopped");
        network_set_ethernet_state(NET_STATE_ETHERNET_DOWN);
        s_connected = false;
        break;

    default:
        break;
    }
}

static void got_ip_event_handler(void *arg,
                                 esp_event_base_t event_base,
                                 int32_t event_id,
                                 void *event_data)
{
    (void)arg; (void)event_base; (void)event_id;
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    update_eth_link_speed();
    network_set_ethernet_state(NET_STATE_ETHERNET_UP);
    ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    evt_log(EVT_NET_READY, 2, 0);
}

// =====================================================
// ETHERNET INIT - W5500 (ручная инициализация)
// =====================================================

esp_err_t ethernet_init(void)
{
    ESP_LOGI(TAG, "Initializing W5500 Ethernet (manual mode)...");

    esp_err_t err = ESP_OK;
    esp_eth_mac_t *mac = NULL;
    esp_eth_phy_t *phy = NULL;

    // -------------------------------------------------
    // 1. NETIF
    // -------------------------------------------------
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&cfg);
    if (!s_eth_netif) {
        ESP_LOGE(TAG, "Failed to create Ethernet netif");
        return ESP_FAIL;
    }

    // -------------------------------------------------
    // 2. IP CONFIGURATION
    // -------------------------------------------------
    if (net_cfg.dhcp_enabled) {
        ESP_LOGI(TAG, "Using DHCP mode");
    } else {
        ESP_LOGI(TAG, "Using static IP: %s", net_cfg.ip);

        esp_netif_dhcpc_stop(s_eth_netif);

        esp_netif_ip_info_t ip_info = {0};
        inet_pton(AF_INET, net_cfg.ip, &ip_info.ip);
        inet_pton(AF_INET, net_cfg.mask, &ip_info.netmask);
        inet_pton(AF_INET, net_cfg.gateway, &ip_info.gw);

        err = esp_netif_set_ip_info(s_eth_netif, &ip_info);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to configure static IP: %s",
                     esp_err_to_name(err));
            goto fail;
        }
    }

    // -------------------------------------------------
    // 3. АППАРАТНЫЙ СБРОС W5500
    // -------------------------------------------------
    gpio_set_direction(W5500_PIN_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(W5500_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(W5500_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_LOGI(TAG, "W5500 hardware reset performed");

    // -------------------------------------------------
    // 4. УСТАНОВКА СЕРВИСА ПРЕРЫВАНИЙ GPIO
    // -------------------------------------------------
    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to install GPIO ISR service: %s", esp_err_to_name(err));
        goto fail;
    }
    ESP_LOGI(TAG, "GPIO ISR service installed");

    // -------------------------------------------------
    // 5. SPI BUS
    // -------------------------------------------------
    spi_bus_config_t bus_config = {
        .mosi_io_num = W5500_PIN_MOSI,
        .miso_io_num = W5500_PIN_MISO,
        .sclk_io_num = W5500_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 1600,
    };

    err = spi_bus_initialize(W5500_SPI_HOST, &bus_config, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus initialization failed: %s", esp_err_to_name(err));
        goto fail;
    }
    s_spi_bus_initialized = true;

    // -------------------------------------------------
    // 6. SPI DEVICE
    // -------------------------------------------------
    spi_device_interface_config_t spi_devcfg = {
        .command_bits = 0,
        .address_bits = 0,
        .mode = 0,
        .clock_speed_hz = W5500_SPI_CLOCK_HZ,
        .spics_io_num = W5500_PIN_CS,
        .queue_size = 20,
    };

    // -------------------------------------------------
    // 7. MAC & PHY
    // -------------------------------------------------
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_w5500_config_t w5500_config =
        ETH_W5500_DEFAULT_CONFIG(W5500_SPI_HOST, &spi_devcfg);

    w5500_config.base.int_gpio_num = W5500_PIN_INT;
    w5500_config.base.poll_period_ms = 0;
  //  w5500_config.base.int_gpio_num = -1;   // Отключаем линию INT
  //  w5500_config.base.poll_period_ms = 10; // Включаем опрос каждые 10 мс

    mac = esp_eth_mac_new_w5500(&w5500_config, &mac_config);
    if (!mac) {
        ESP_LOGE(TAG, "Failed to create W5500 MAC");
        err = ESP_FAIL;
        goto fail;
    }

    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.reset_gpio_num = -1;   // сброс уже выполнен вручную
    phy_config.phy_addr = 1;          // PHY-адрес W5500

    phy = esp_eth_phy_new_w5500(&phy_config);
    if (!phy) {
        ESP_LOGE(TAG, "Failed to create W5500 PHY");
        err = ESP_FAIL;
        goto fail;
    }

    // -------------------------------------------------
// 8. INSTALL DRIVER
// -------------------------------------------------
esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
err = esp_eth_driver_install(&eth_config, &s_eth_handle);
if (err != ESP_OK) {
    ESP_LOGE(TAG, "Ethernet install failed: %s", esp_err_to_name(err));
    s_eth_handle = NULL;
    goto fail;
}

// -------------------------------------------------
// 9. ГЕНЕРАЦИЯ И УСТАНОВКА MAC-АДРЕСА (ДО netif glue!)
// -------------------------------------------------
// W5500 не имеет своего MAC. Берём уникальный идентификатор из ESP32:
// сначала пробуем ESP_MAC_ETH (рассчитывается из базового MAC чипа),
// если не задан — деривируем из базового MAC с локально-администрируемым битом.
uint8_t eth_mac[6] = {0};
esp_err_t mac_err = esp_read_mac(eth_mac, ESP_MAC_ETH);

bool mac_all_zero = (eth_mac[0] | eth_mac[1] | eth_mac[2] |
                     eth_mac[3] | eth_mac[4] | eth_mac[5]) == 0;
bool mac_all_ff   = (eth_mac[0] & eth_mac[1] & eth_mac[2] &
                     eth_mac[3] & eth_mac[4] & eth_mac[5]) == 0xFF;

if (mac_err != ESP_OK || mac_all_zero || mac_all_ff) {
    ESP_LOGW(TAG, "ESP_MAC_ETH not available, deriving from base MAC");

    esp_efuse_mac_get_default(eth_mac);        // базовый MAC (WiFi STA)
    // Делаем адрес локально-администрируемым и unicast:
    //   бит 0 = 0 (unicast), бит 1 = 1 (locally administered)
    eth_mac[0] = (eth_mac[0] & 0xFC) | 0x02;
    // Сдвигаем последний байт, чтобы MAC W5500 не совпадал с WiFi STA/AP
    eth_mac[5] ^= 0xA5;
}

err = esp_eth_ioctl(s_eth_handle, ETH_CMD_S_MAC_ADDR, eth_mac);
if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to set MAC address: %s", esp_err_to_name(err));
    goto fail;
}
ESP_LOGI(TAG, "W5500 MAC address set to %02x:%02x:%02x:%02x:%02x:%02x",
         eth_mac[0], eth_mac[1], eth_mac[2],
         eth_mac[3], eth_mac[4], eth_mac[5]);

// -------------------------------------------------
// 10. ATTACH NETIF / EVENTS / HOOKS
// -------------------------------------------------
// ВАЖНО: netif glue создаётся ПОСЛЕ установки MAC,
// поэтому netif->hwaddr сразу получит корректное значение.
esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(s_eth_handle));

ESP_ERROR_CHECK(
    esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                               &eth_event_handler, NULL));
ESP_ERROR_CHECK(
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                               &got_ip_event_handler, NULL));

ESP_ERROR_CHECK(
    esp_eth_update_input_path(s_eth_handle, eth_input_hook, s_eth_netif));

struct netif *lwip_netif = esp_netif_get_netif_impl(s_eth_netif);
if (lwip_netif) {
    s_orig_linkoutput = lwip_netif->linkoutput;
    lwip_netif->linkoutput = eth_tx_hook;
} else {
    ESP_LOGW(TAG, "lwIP netif not available, TX accounting disabled");
}

// -------------------------------------------------
// 11. START
// -------------------------------------------------
err = esp_eth_start(s_eth_handle);
if (err != ESP_OK) {
    ESP_LOGE(TAG, "Ethernet start failed: %s", esp_err_to_name(err));
    goto fail;
}

ESP_LOGI(TAG, "W5500 Ethernet started successfully");
return ESP_OK;

fail:
    if (phy) phy->del(phy);
    if (mac) mac->del(mac);
    if (s_spi_bus_initialized) {
        spi_bus_free(W5500_SPI_HOST);
        s_spi_bus_initialized = false;
    }
    if (s_eth_netif) {
        esp_netif_destroy(s_eth_netif);
        s_eth_netif = NULL;
    }
    s_eth_handle = NULL;
    return err;
}

// =====================================================
// DEINIT
// =====================================================

esp_err_t ethernet_deinit(void)
{
    if (s_eth_netif && s_orig_linkoutput) {
        struct netif *lwip_netif = esp_netif_get_netif_impl(s_eth_netif);
        if (lwip_netif && lwip_netif->linkoutput == eth_tx_hook) {
            lwip_netif->linkoutput = s_orig_linkoutput;
        }
    }
    s_orig_linkoutput = NULL;

    if (s_eth_handle) {
        esp_eth_stop(s_eth_handle);
        esp_eth_driver_uninstall(s_eth_handle);
        s_eth_handle = NULL;
    }

    if (s_eth_netif) {
        esp_netif_destroy(s_eth_netif);
        s_eth_netif = NULL;
    }

    if (s_spi_bus_initialized) {
        spi_bus_free(W5500_SPI_HOST);
        s_spi_bus_initialized = false;
    }

    s_connected = false;
    ESP_LOGI(TAG, "W5500 Ethernet stopped");
    return ESP_OK;
}

// =====================================================
// STATUS
// =====================================================

bool ethernet_is_connected(void)
{
    return s_connected;
}

esp_netif_ip_info_t ethernet_get_ip_info(void)
{
    esp_netif_ip_info_t info = {0};
    if (s_eth_netif) {
        esp_netif_get_ip_info(s_eth_netif, &info);
    }
    return info;
}

// =====================================================
// START MONITORING
// =====================================================

void ethernet_start_traffic_monitoring(void)
{
    xTaskCreate(ethernet_traffic_task, "eth_traffic", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "Ethernet traffic monitoring started");
}

