#ifndef _APP_WEB_H
#define _APP_WEB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *data;
    size_t len;
    int payload_len;
    int payload_offset;
    uint8_t op_code;
    bool fin;
} app_web_websocket_data_t;

typedef void (*app_web_websocket_data_callback_t)(
    const app_web_websocket_data_t *chunk, void *user_ctx);

void app_web_init(void);
void app_web_config_main(void);
bool app_web_wifi_connect_start(const char *ssid, const char *password);
bool app_web_wifi_is_connected(void);
bool app_web_websocket_connect_start(void);
/*
 * Registers the application data receiver. The callback runs in the
 * WebSocket client task and chunk->data is only valid during the callback;
 * copy it before returning. Pass NULL to unregister.
 */
void app_web_websocket_register_data_callback(
    app_web_websocket_data_callback_t callback, void *user_ctx);
bool app_web_is_websocket_connected(void);
int app_web_send_binary(const uint8_t *data, size_t len);
int app_web_check_config(void);
int app_web_config_get(char *ssid, size_t ssid_size, char *password, size_t password_size);

typedef enum {
    APP_WEB_STATE_NONE = 0,
    APP_WEB_STATE_START,
    APP_WEB_STATE_WAITING_FOR_CONNECTION,
    APP_WEB_STATE_CONNECTED,
    APP_WEB_STATE_IDLE,
    APP_WEB_STATE_DISCONNECTED,
    APP_WEB_STATE_MAX
} app_web_state_t;

#endif
