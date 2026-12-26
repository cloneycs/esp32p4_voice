#ifndef _ESP32C6_WIFI_H_
#define _ESP32C6_WIFI_H_

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_wifi_remote.h"
#include "esp_log.h"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1
#define WIFI_SCAN_DONE_BIT BIT2

#define WIFI_INIT_MODE_STA 0
#define WIFI_INIT_MODE_AP 1

typedef enum {
    ESP32C6_WIFI_EVENT_NONE = 0,
    ESP32C6_WIFI_EVENT_START,
    ESP32C6_WIFI_EVENT_CONNECTED,
    ESP32C6_WIFI_EVENT_DISCONNECTED,
    ESP32C6_WIFI_EVENT_GOT_IP,
    ESP32C6_WIFI_EVENT_SCAN_DONE,
    ESP32C6_WIFI_EVENT_MAX
} esp32c6_wifi_event_t;

extern EventGroupHandle_t wifi_event_group;

void esp32c6_wifi_init(void);

/* STA Interfaces */
void esp32c6_wifi_connect(uint8_t *ssid, uint8_t *password);
void esp32c6_wifi_disconnect(void);
esp_err_t esp32c6_wifi_scan_start(void);
int esp32c6_wifi_get_scan_results(wifi_ap_record_t *ap_list, uint16_t *ap_count);
esp32c6_wifi_event_t esp32c6_wifi_get_event(void);

/* AP Interfaces */

#endif // _ESP32C6_WIFI_H_
