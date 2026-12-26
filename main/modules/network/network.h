#ifndef _NETORK_H_
#define _NETORK_H_

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "esp_websocket_client.h"
#include "esp_wifi_remote.h"

#define NETWORK_WIFI_SCAN_MAX_RESULTS 20
#define NETWORK_WIFI_SCAN_DEFAULT_TIMEOUT_MS 10000

#define NETWORK_WIFI_SCAN_OK 0
#define NETWORK_WIFI_SCAN_ERR_INVALID_ARGUMENT -1
#define NETWORK_WIFI_SCAN_ERR_BUSY -2
#define NETWORK_WIFI_SCAN_ERR_TIMEOUT -3
#define NETWORK_WIFI_SCAN_ERR_BUFFER_TOO_SMALL -4
#define NETWORK_WIFI_SCAN_ERR_DRIVER -5

typedef enum {
    NETWORK_STATE_NONE = 0,
    NETWORK_STATE_START,
    NETWORK_STATE_IDLE,
    NETWORK_STATE_CONNECTING,
    NETWORK_STATE_CONNECTED,
    NETWORK_STATE_DISCONNECTING,
    NETWORK_STATE_DISCONNECTED,
    NETWORK_STATE_SCANNING,
    NETWORK_STATE_SCAN_DONE,
    NETWORK_STATE_MAX
} network_state_t;

void network_init(void);
int network_get_state(void);
bool network_wifi_is_connected(void);
int network_wifi_connect(const char *ssid, const char *password);
int network_wifi_disconnect(void);
int network_wifi_scan_start(void);
int network_wifi_get_scan_results(wifi_ap_record_t *ap_list, uint16_t *ap_count);
int network_wifi_scan(wifi_ap_record_t *ap_list, uint16_t *ap_count,
                      uint32_t timeout_ms);

esp_websocket_client_handle_t network_websocket_create(const char *url, int port, esp_event_handler_t websocket_event_handler);
int network_websocket_connect(esp_websocket_client_handle_t client);
bool network_websocket_is_connected(esp_websocket_client_handle_t client);
int network_websocket_send_text(esp_websocket_client_handle_t client, const char *data, int len);
int network_websocket_send_binary(esp_websocket_client_handle_t client, const uint8_t *data, int len);
int network_websocket_close(esp_websocket_client_handle_t client);
int network_websocket_destroy(esp_websocket_client_handle_t client);

#endif // _NETORK_H_
