#include "network.h"
#include "esp32c6_wifi.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

const char *TAG = "network_module";
/*
 * Sends run in app_audio's dedicated task. A moderate timeout absorbs short
 * Wi-Fi/SDIO stalls without holding an audio buffer for seconds. A timed-out
 * write makes esp_websocket_client abort and reconnect the socket.
 */
#define NETWORK_WS_SEND_TIMEOUT_MS 1000

static volatile network_state_t network_state = NETWORK_STATE_NONE;

static bool network_wifi_scan_state_is_valid(void)
{
    network_state_t state = network_state;
    return state == NETWORK_STATE_IDLE ||
           state == NETWORK_STATE_CONNECTED ||
           state == NETWORK_STATE_DISCONNECTED;
}

static void wifi_task(void *pvParam)
{
    while(1) {

        switch(network_state) {
            case NETWORK_STATE_NONE:
                network_state = NETWORK_STATE_START;
                break;
            case NETWORK_STATE_START:
                esp32c6_wifi_init();
                network_state = NETWORK_STATE_IDLE;
                break;
            case NETWORK_STATE_IDLE:
                // Idle state, waiting for connection
                break;
            case NETWORK_STATE_CONNECTING:
                if (network_wifi_is_connected()) {
                    network_state = NETWORK_STATE_CONNECTED;
                    ESP_LOGI(TAG, "WiFi connected successfully.");
                } else if (wifi_event_group != NULL &&
                           (xEventGroupGetBits(wifi_event_group) & WIFI_FAIL_BIT)) {
                    network_state = NETWORK_STATE_DISCONNECTED;
                }
                break;
            case NETWORK_STATE_CONNECTED:
                if (!network_wifi_is_connected()) {
                    network_state = NETWORK_STATE_DISCONNECTED;
                    ESP_LOGW(TAG, "WiFi disconnected.");
                }
                break;
            case NETWORK_STATE_DISCONNECTING:
                if (esp32c6_wifi_get_event() == ESP32C6_WIFI_EVENT_DISCONNECTED) {
                    network_state = NETWORK_STATE_DISCONNECTED;
                    ESP_LOGI(TAG, "WiFi disconnected successfully.");
                }
                break;
            case NETWORK_STATE_DISCONNECTED:
                network_state = NETWORK_STATE_IDLE; // Transition back to idle after disconnection
                break;
            case NETWORK_STATE_SCANNING:
                if (wifi_event_group != NULL &&
                    (xEventGroupGetBits(wifi_event_group) & WIFI_SCAN_DONE_BIT)) {
                    network_state = NETWORK_STATE_SCAN_DONE;
                }
                break;
            case NETWORK_STATE_SCAN_DONE:
                break;
            default:
                break;
        }

        vTaskDelay(10 / portTICK_PERIOD_MS);
    }
}

/* Network WIFI Initialization */
bool network_wifi_is_initialized(void)
{
    return network_state != NETWORK_STATE_NONE;
}

/* Network WIFI STA interfaces */
int network_wifi_connect(const char *ssid, const char *password)
{
    if (wifi_event_group != NULL) {
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    }
    esp32c6_wifi_connect((uint8_t *)ssid, (uint8_t *)password);
    network_state = NETWORK_STATE_CONNECTING;
    return 0; // Return 0 for success, you can modify this based on actual connection status
}

int network_wifi_disconnect(void)
{
    esp32c6_wifi_disconnect();
    if (wifi_event_group != NULL) {
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
    network_state = NETWORK_STATE_DISCONNECTING;
    return 0; // Return 0 for success, you can modify this based on actual disconnection status
}

bool network_wifi_is_connected(void)
{
    return wifi_event_group != NULL &&
           (xEventGroupGetBits(wifi_event_group) & WIFI_CONNECTED_BIT) != 0;
}

int network_get_state(void)
{
    return network_state;
}

int network_wifi_scan_start(void)
{
    if (!network_wifi_scan_state_is_valid()) {
        ESP_LOGW(TAG, "WiFi scan unavailable in state %d", network_state);
        return NETWORK_WIFI_SCAN_ERR_BUSY;
    }

    xEventGroupClearBits(wifi_event_group, WIFI_SCAN_DONE_BIT);
    esp_err_t err = esp32c6_wifi_scan_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WiFi scan: %s", esp_err_to_name(err));
        return NETWORK_WIFI_SCAN_ERR_DRIVER;
    }

    network_state = NETWORK_STATE_SCANNING;
    return NETWORK_WIFI_SCAN_OK;
}

int network_wifi_get_scan_results(wifi_ap_record_t *ap_list, uint16_t *ap_count)
{
    int ret = esp32c6_wifi_get_scan_results(ap_list, ap_count);
    if (ret == 0) {
        return NETWORK_WIFI_SCAN_OK;
    }
    if (ret == -2) {
        return NETWORK_WIFI_SCAN_ERR_BUFFER_TOO_SMALL;
    }
    return NETWORK_WIFI_SCAN_ERR_INVALID_ARGUMENT;
}

int network_wifi_scan(wifi_ap_record_t *ap_list, uint16_t *ap_count,
                      uint32_t timeout_ms)
{
    if (ap_list == NULL || ap_count == NULL || *ap_count == 0) {
        return NETWORK_WIFI_SCAN_ERR_INVALID_ARGUMENT;
    }

    int ret = network_wifi_scan_start();
    if (ret != NETWORK_WIFI_SCAN_OK) {
        return ret;
    }

    TickType_t timeout_ticks = timeout_ms == 0
                                   ? pdMS_TO_TICKS(NETWORK_WIFI_SCAN_DEFAULT_TIMEOUT_MS)
                                   : pdMS_TO_TICKS(timeout_ms);
    EventBits_t bits = xEventGroupWaitBits(wifi_event_group, WIFI_SCAN_DONE_BIT,
                                           pdTRUE, pdFALSE, timeout_ticks);
    if ((bits & WIFI_SCAN_DONE_BIT) == 0) {
        ESP_LOGW(TAG, "WiFi scan timed out");
        network_state = network_wifi_is_connected()
                            ? NETWORK_STATE_CONNECTED
                            : NETWORK_STATE_IDLE;
        return NETWORK_WIFI_SCAN_ERR_TIMEOUT;
    }

    network_state = NETWORK_STATE_SCAN_DONE;
    ret = network_wifi_get_scan_results(ap_list, ap_count);
    network_state = network_wifi_is_connected()
                        ? NETWORK_STATE_CONNECTED
                        : NETWORK_STATE_IDLE;
    return ret;
}

/* Network WIFI AP interfaces */

/* Websocket interfaces */
esp_websocket_client_handle_t network_websocket_create(const char *url, int port, esp_event_handler_t websocket_event_handler)
{
    esp_websocket_client_config_t websocket_cfg = {
        .uri = url,
        .port = port,
        .network_timeout_ms = 5000,
        .reconnect_timeout_ms = 2000,
    };
    esp_websocket_client_handle_t client = esp_websocket_client_init(&websocket_cfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to create WebSocket client");
        return NULL;
    }
    if (esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY,
                                      websocket_event_handler, (void *)client) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register WebSocket events");
        esp_websocket_client_destroy(client);
        return NULL;
    }
    return client;
}

int network_websocket_connect(esp_websocket_client_handle_t client)
{
    if (client == NULL) {
        ESP_LOGE(TAG, "WebSocket client is NULL");
        return -1;
    }
    if (esp_websocket_client_start(client) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WebSocket client");
        return -1;
    }
    return 0;
}

bool network_websocket_is_connected(esp_websocket_client_handle_t client)
{
    return client != NULL && esp_websocket_client_is_connected(client);
}

int network_websocket_send_text(esp_websocket_client_handle_t client, const char *data, int len)
{
    if (client == NULL) {
        ESP_LOGE(TAG, "WebSocket client is NULL");
        return -1;
    }
    int ret = esp_websocket_client_send_text(client, data, len,
                                             pdMS_TO_TICKS(NETWORK_WS_SEND_TIMEOUT_MS));
    if (ret < 0) {
        ESP_LOGE(TAG, "Failed to send WebSocket message");
    }
    return ret;
}

int network_websocket_send_binary(esp_websocket_client_handle_t client, const uint8_t *data, int len)
{
    if (client == NULL) {
        ESP_LOGE(TAG, "WebSocket client is NULL");
        return -1;
    }
    int ret = esp_websocket_client_send_bin(
        client, (const char *)data, len, pdMS_TO_TICKS(NETWORK_WS_SEND_TIMEOUT_MS));
    if (ret < 0) {
        ESP_LOGE(TAG, "Failed to send WebSocket binary message");
    }
    return ret;
}

int network_websocket_close(esp_websocket_client_handle_t client)
{
    if (client == NULL) {
        ESP_LOGE(TAG, "WebSocket client is NULL");
        return -1;
    }
    if (esp_websocket_client_stop(client) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to stop WebSocket client");
        return -1;
    }
    esp_websocket_client_destroy(client);
    return 0;
}

int network_websocket_destroy(esp_websocket_client_handle_t client)
{
    if (client == NULL) {
        ESP_LOGE(TAG, "WebSocket client is NULL");
        return -1;
    }
    esp_websocket_client_destroy(client);
    return 0;
}

void network_init(void)
{
    xTaskCreatePinnedToCore(&wifi_task, "wifi_task", 8 * 1024, (void*)NULL, 5, NULL, 0);
    // Initialize network components here
}
