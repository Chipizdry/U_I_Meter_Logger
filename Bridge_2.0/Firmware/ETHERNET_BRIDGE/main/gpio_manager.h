


#ifndef GPIO_MANAGER_H
#define GPIO_MANAGER_H

#include "driver/gpio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// ===== Пины =====
#define GPIO_RESET_BUTTON    4    // Кнопка Reset
#define GPIO_STATUS_LED      5    // Светодиод статуса
#define GPIO_NET_LED         6    // Светодиод сети 
#define GPIO_ERROR_LED       7   // Светодиод ошибок 
#define GPIO_MODE_CHANGE     3  //8  // Переключение режима RS485-RS232 
#define GPIO_LINK_INDICATOR  8//15    // Индикатор связи 
#define RS485_DE_PIN         21   // RS485 DE pin
#define ETH_RST_PIN          16   //Phy reset


// ===== Публичные функции =====
esp_err_t gpio_manager_init(void);
void gpio_manager_task(void *arg);

void gpio_set_status_led(bool state);
void gpio_set_net_led(bool state);
void gpio_blink_status_led(int times, int delay_ms);
void gpio_indicate_error(void);
void gpio_led_selftest(void);
void reset_to_factory_defaults(void);
void gpio_link_led(bool state);

#ifdef __cplusplus
}
#endif

#endif // GPIO_MANAGER_H



