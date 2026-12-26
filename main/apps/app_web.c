#include "app_web.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "network.h"

#include "esp_log.h"

#include "esp_http_server.h"
#include "esp_websocket_client.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_WEB_CONFIG_PATH "/spiffs/config.json"
#define APP_WEB_CONFIG_PAGE_PATH "/spiffs/config.html"
#define APP_WEB_INDEX_PATH "/spiffs/index.html"
#define APP_WEB_CONFIG_TASK_STACK_SIZE (6 * 1024)

static esp_websocket_client_handle_t websocket_client = NULL;
static app_web_state_t app_web_state = APP_WEB_STATE_NONE;
static volatile bool websocket_connected = false;
static portMUX_TYPE websocket_start_lock = portMUX_INITIALIZER_UNLOCKED;
static bool websocket_start_requested = false;
static portMUX_TYPE websocket_data_callback_lock =
    portMUX_INITIALIZER_UNLOCKED;
static app_web_websocket_data_callback_t websocket_data_callback = NULL;
static void *websocket_data_user_ctx = NULL;
EXT_RAM_BSS_ATTR static uint8_t config_buffer[1024];
static httpd_handle_t server = NULL;

static void app_web_config_task(void *pvParam);

static void app_web_websocket_data_handler(void *handler_arg,
                                           esp_event_base_t base, int32_t id,
                                           void *event_data)
{
    (void)handler_arg;

    if (base != WEBSOCKET_EVENTS || id != WEBSOCKET_EVENT_DATA ||
        event_data == NULL) {
        return;
    }

    const esp_websocket_event_data_t *data =
        (const esp_websocket_event_data_t *)event_data;
    if (data->data_ptr == NULL || data->data_len <= 0) {
        return;
    }

    app_web_websocket_data_callback_t callback;
    void *user_ctx;
    portENTER_CRITICAL(&websocket_data_callback_lock);
    callback = websocket_data_callback;
    user_ctx = websocket_data_user_ctx;
    portEXIT_CRITICAL(&websocket_data_callback_lock);

    if (callback == NULL) {
        return;
    }

    app_web_websocket_data_t chunk = {
        .data = (const uint8_t *)data->data_ptr,
        .len = (size_t)data->data_len,
        .payload_len = data->payload_len,
        .payload_offset = data->payload_offset,
        .op_code = data->op_code,
        .fin = data->fin,
    };
    callback(&chunk, user_ctx);
}

void app_web_event_handler(void* handler_arg, esp_event_base_t base, int32_t id, void* event_data)
{
    (void)handler_arg;

    if (base != WEBSOCKET_EVENTS) {
        return;
    }

    switch ((esp_websocket_event_id_t)id) {
        case WEBSOCKET_EVENT_CONNECTED:
            websocket_connected = true;
            ESP_LOGI("app_web", "WebSocket connected");
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            websocket_connected = false;
            ESP_LOGW("app_web", "WebSocket disconnected");
            break;
        case WEBSOCKET_EVENT_ERROR: {
            websocket_connected = false;
            const esp_websocket_event_data_t *data = (const esp_websocket_event_data_t *)event_data;
            if (data != NULL) {
                ESP_LOGE("app_web", "WebSocket error type=%d, handshake=%d, errno=%d",
                         data->error_handle.error_type,
                         data->error_handle.esp_ws_handshake_status_code,
                         data->error_handle.esp_transport_sock_errno);
            }
            break;
        }
        default:
            break;
    }
}

static void app_web_task(void *pvParam)
{
    while(1)
    {
        switch(app_web_state) {
            case APP_WEB_STATE_NONE:
                break;
            case APP_WEB_STATE_START:
                app_web_state = network_wifi_is_connected()
                                    ? APP_WEB_STATE_CONNECTED
                                    : APP_WEB_STATE_WAITING_FOR_CONNECTION;
                break;
            case APP_WEB_STATE_WAITING_FOR_CONNECTION:
                if (network_wifi_is_connected()) {
                    ESP_LOGI("app_web", "WiFi has an IP address, starting WebSocket");
                    app_web_state = APP_WEB_STATE_CONNECTED;
                }
                break;
            case APP_WEB_STATE_CONNECTED:
                if (app_web_websocket_connect_start()) {
                    app_web_state = APP_WEB_STATE_IDLE;
                } else {
                    ESP_LOGE("app_web", "Failed to connect WebSocket");
                    app_web_state = APP_WEB_STATE_DISCONNECTED;
                }
                break;
            case APP_WEB_STATE_IDLE:
                // Handle idle state
                break;
            case APP_WEB_STATE_DISCONNECTED:
                // esp_websocket_client reconnects automatically after network errors.
                vTaskDelay(pdMS_TO_TICKS(5000));
                app_web_state = network_wifi_is_connected() ? APP_WEB_STATE_CONNECTED
                                                            : APP_WEB_STATE_START;
                break;
            default:
                break;
        }
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
    // Web application task implementation
}

void app_web_init(void)
{
    BaseType_t result = xTaskCreatePinnedToCore(
        &app_web_config_task, "app_web_config", APP_WEB_CONFIG_TASK_STACK_SIZE,
        NULL, 4, NULL, 0);
    if (result != pdPASS) {
        ESP_LOGE("app_web", "Failed to create HTTP server task");
    }

    websocket_client = network_websocket_create("ws://192.168.31.227", 8765, app_web_event_handler);
    if (websocket_client == NULL) {
        ESP_LOGE("app_web", "Failed to create WebSocket client");
        return;
    }
    if (esp_websocket_register_events(websocket_client, WEBSOCKET_EVENT_DATA,
                                      app_web_websocket_data_handler,
                                      NULL) != ESP_OK) {
        ESP_LOGE("app_web", "Failed to register WebSocket data handler");
        network_websocket_destroy(websocket_client);
        websocket_client = NULL;
        return;
    }
    ESP_LOGI("app_web", "WebSocket data handler registered");
    xTaskCreatePinnedToCore(&app_web_task, "app_web_task", 8 * 1024, (void*)NULL, 6, NULL, 0);
    // Initialize the web application
}

bool app_web_wifi_connect_start(const char *ssid, const char *password)
{
    bool result;
    if (app_web_state != APP_WEB_STATE_WAITING_FOR_CONNECTION) {
        result = (network_wifi_connect(ssid, password) == 0);
        if (result) {
            app_web_state = APP_WEB_STATE_WAITING_FOR_CONNECTION;
        }
    } else {
        result = false; // Already in a connection process
    }

    return result;
}

bool app_web_wifi_is_connected(void)
{
    return network_wifi_is_connected();
}

void app_web_websocket_register_data_callback(
    app_web_websocket_data_callback_t callback, void *user_ctx)
{
    portENTER_CRITICAL(&websocket_data_callback_lock);
    websocket_data_callback = callback;
    websocket_data_user_ctx = user_ctx;
    portEXIT_CRITICAL(&websocket_data_callback_lock);
}

bool app_web_websocket_connect_start(void)
{
    if (websocket_client == NULL || !network_wifi_is_connected()) {
        return false;
    }

    bool start_now = false;
    portENTER_CRITICAL(&websocket_start_lock);
    if (!websocket_start_requested) {
        websocket_start_requested = true;
        start_now = true;
    }
    portEXIT_CRITICAL(&websocket_start_lock);

    if (!start_now) {
        return true;
    }

    if (network_websocket_connect(websocket_client) != 0) {
        portENTER_CRITICAL(&websocket_start_lock);
        websocket_start_requested = false;
        portEXIT_CRITICAL(&websocket_start_lock);
        return false;
    }

    ESP_LOGI("app_web", "WebSocket start requested after WiFi connection");
    return true;
}

bool app_web_is_websocket_connected(void)
{
    return websocket_client != NULL &&
           websocket_connected &&
           network_websocket_is_connected(websocket_client);
}

int app_web_send_binary(const uint8_t *data, size_t len)
{
    if (!app_web_is_websocket_connected()) {
        return -1;
    }
    if (len > INT32_MAX) {
        return -1;
    }
    return network_websocket_send_binary(websocket_client, data, (int)len);
}

int app_web_check_config(void)
{
    // Check if the configuration file exists
    FILE *file = fopen(APP_WEB_CONFIG_PATH, "r");
    if (file == NULL) {
        ESP_LOGW("app_web", "Configuration file 'config.json' does not exist");
        return -1; // Configuration file missing
    }
    size_t bytes_read = fread(config_buffer, 1, sizeof(config_buffer) - 1, file);
    config_buffer[bytes_read] = '\0';
    if (bytes_read == 0) {
        ESP_LOGE("app_web", "Configuration file 'config.json' is empty");
        fclose(file);
        return -2;
    }
    cJSON *config_json = cJSON_Parse((const char *)config_buffer);
    if (config_json == NULL) {
        ESP_LOGE("app_web", "Failed to parse 'config.json'");
        fclose(file);
        return -2; // Failed to parse configuration
    }

    // Validate required fields in the configuration
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(config_json, "ssid");
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(config_json, "password");
    if (!cJSON_IsString(ssid) || !cJSON_IsString(password)) {
        ESP_LOGE("app_web", "Invalid configuration: 'ssid' or 'password' missing or not a string");
        cJSON_Delete(config_json);
        fclose(file);
        return -3; // Invalid configuration
    }
    cJSON_Delete(config_json);
    fclose(file);
    return 0; // Configuration is valid
}

int app_web_config_get(char *ssid, size_t ssid_size, char *password, size_t password_size)
{
    FILE *file = fopen(APP_WEB_CONFIG_PATH, "r");
    if (file == NULL) {
        ESP_LOGE("app_web", "Failed to open configuration file 'config.json'");
        return -1; // Configuration file missing
    }
    size_t bytes_read = fread(config_buffer, 1, sizeof(config_buffer) - 1, file);
    config_buffer[bytes_read] = '\0';
    fclose(file);

    cJSON *config_json = cJSON_Parse((const char *)config_buffer);
    if (config_json == NULL) {
        ESP_LOGE("app_web", "Failed to parse 'config.json'");
        return -2; // Failed to parse configuration
    }

    const cJSON *ssid_item = cJSON_GetObjectItemCaseSensitive(config_json, "ssid");
    const cJSON *password_item = cJSON_GetObjectItemCaseSensitive(config_json, "password");
    if (!cJSON_IsString(ssid_item) || !cJSON_IsString(password_item)) {
        ESP_LOGE("app_web", "Invalid configuration: 'ssid' or 'password' missing or not a string");
        cJSON_Delete(config_json);
        return -3; // Invalid configuration
    }

    strncpy(ssid, ssid_item->valuestring, ssid_size - 1);
    ssid[ssid_size - 1] = '\0';
    strncpy(password, password_item->valuestring, password_size - 1);
    password[password_size - 1] = '\0';

    cJSON_Delete(config_json);
    return 0; // Successfully retrieved configuration
}

static esp_err_t send_spiffs_file(httpd_req_t *req, const char *path,
                                  const char *content_type)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        ESP_LOGE("app_web", "Failed to open %s", path);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Web page not found");
    }

    httpd_resp_set_type(req, content_type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char chunk[1024];
    size_t bytes_read;
    while ((bytes_read = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        esp_err_t err = httpd_resp_send_chunk(req, chunk, bytes_read);
        if (err != ESP_OK) {
            fclose(file);
            return err;
        }
    }

    bool read_error = ferror(file) != 0;
    fclose(file);
    if (read_error) {
        ESP_LOGE("app_web", "Failed to read %s", path);
        return ESP_FAIL;
    }

    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    return send_spiffs_file(req, APP_WEB_INDEX_PATH, "text/html; charset=utf-8");
}

static esp_err_t config_get_handler(httpd_req_t *req)
{
    return send_spiffs_file(req, APP_WEB_CONFIG_PAGE_PATH,
                            "text/html; charset=utf-8");
}

static esp_err_t read_request_body(httpd_req_t *req, char *body,
                                   size_t body_size, size_t *body_length)
{
    if (req->content_len <= 0 || (size_t)req->content_len >= body_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    size_t received_total = 0;
    int timeout_retries = 0;
    while (received_total < (size_t)req->content_len) {
        int received = httpd_req_recv(req, body + received_total,
                                     (size_t)req->content_len - received_total);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeout_retries <= 3) {
                continue;
            }
            return ESP_ERR_TIMEOUT;
        }
        if (received <= 0) {
            return ESP_FAIL;
        }
        timeout_retries = 0;
        received_total += received;
    }

    body[received_total] = '\0';
    *body_length = received_total;
    return ESP_OK;
}

static int hex_value(char value)
{
    if (value >= '0' && value <= '9') {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
        return value - 'a' + 10;
    }
    if (value >= 'A' && value <= 'F') {
        return value - 'A' + 10;
    }
    return -1;
}

static void url_decode_inplace(char *value)
{
    size_t read_index = 0;
    size_t write_index = 0;

    while (value[read_index] != '\0') {
        if (value[read_index] == '+') {
            value[write_index++] = ' ';
            read_index++;
        } else if (value[read_index] == '%' &&
                   hex_value(value[read_index + 1]) >= 0 &&
                   hex_value(value[read_index + 2]) >= 0) {
            value[write_index++] =
                (char)((hex_value(value[read_index + 1]) << 4) |
                       hex_value(value[read_index + 2]));
            read_index += 3;
        } else {
            value[write_index++] = value[read_index++];
        }
    }
    value[write_index] = '\0';
}

static esp_err_t save_wifi_config(const char *ssid, const char *password)
{
    cJSON *config = cJSON_CreateObject();
    if (config == NULL) {
        return ESP_ERR_NO_MEM;
    }

    cJSON_AddStringToObject(config, "ssid", ssid);
    cJSON_AddStringToObject(config, "password", password);
    char *json = cJSON_PrintUnformatted(config);
    cJSON_Delete(config);
    if (json == NULL) {
        return ESP_ERR_NO_MEM;
    }

    FILE *file = fopen(APP_WEB_CONFIG_PATH, "w");
    if (file == NULL) {
        ESP_LOGE("app_web", "Failed to open %s for writing", APP_WEB_CONFIG_PATH);
        cJSON_free(json);
        return ESP_FAIL;
    }

    size_t json_length = strlen(json);
    size_t written = fwrite(json, 1, json_length, file);
    bool write_error = written != json_length;
    if (fclose(file) != 0) {
        write_error = true;
    }
    cJSON_free(json);
    return write_error ? ESP_FAIL : ESP_OK;
}

static esp_err_t config_post_handler(httpd_req_t *req)
{
    char body[256];
    size_t body_length = 0;
    esp_err_t err = read_request_body(req, body, sizeof(body), &body_length);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "Invalid configuration request");
    }
    (void)body_length;

    char ssid[33] = {0};
    char password[65] = {0};
    if (httpd_query_key_value(body, "ssid", ssid, sizeof(ssid)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "SSID is required");
    }
    httpd_query_key_value(body, "password", password, sizeof(password));

    url_decode_inplace(ssid);
    url_decode_inplace(password);

    size_t ssid_length = strlen(ssid);
    size_t password_length = strlen(password);
    if (ssid_length == 0 || ssid_length > 32 || password_length > 64 ||
        (password_length > 0 && password_length < 8)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "Invalid SSID or password length");
    }

    err = save_wifi_config(ssid, password);
    if (err != ESP_OK) {
        ESP_LOGE("app_web", "Failed to save Wi-Fi configuration: %s",
                 esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Failed to save configuration");
    }

    bool reconnect_started = app_web_wifi_connect_start(ssid, password);
    const char *location = reconnect_started
                               ? "/config?saved=1"
                               : "/config?saved=1&pending=1";
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

static const char *network_state_name(int state)
{
    switch ((network_state_t)state) {
        case NETWORK_STATE_NONE:
            return "starting";
        case NETWORK_STATE_START:
            return "initializing";
        case NETWORK_STATE_IDLE:
            return "idle";
        case NETWORK_STATE_CONNECTING:
            return "connecting";
        case NETWORK_STATE_CONNECTED:
            return "connected";
        case NETWORK_STATE_DISCONNECTING:
            return "disconnecting";
        case NETWORK_STATE_DISCONNECTED:
            return "disconnected";
        case NETWORK_STATE_SCANNING:
            return "scanning";
        case NETWORK_STATE_SCAN_DONE:
            return "scan_done";
        default:
            return "unknown";
    }
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    char response[256];
    snprintf(response, sizeof(response),
             "{\"wifi_connected\":%s,"
             "\"websocket_connected\":%s,"
             "\"state\":\"%s\","
             "\"battery_available\":false,"
             "\"battery_percent\":null,"
             "\"battery_voltage\":null}",
             network_wifi_is_connected() ? "true" : "false",
             app_web_is_websocket_connected() ? "true" : "false",
             network_state_name(network_get_state()));

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
}

static int compare_ap_rssi(const void *left, const void *right)
{
    const wifi_ap_record_t *left_ap = (const wifi_ap_record_t *)left;
    const wifi_ap_record_t *right_ap = (const wifi_ap_record_t *)right;
    return (int)right_ap->rssi - (int)left_ap->rssi;
}

static esp_err_t scan_get_handler(httpd_req_t *req)
{
    wifi_ap_record_t *networks = calloc(NETWORK_WIFI_SCAN_MAX_RESULTS,
                                       sizeof(*networks));
    if (networks == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Insufficient memory for Wi-Fi scan");
    }

    uint16_t network_count = NETWORK_WIFI_SCAN_MAX_RESULTS;
    int scan_result = network_wifi_scan(
        networks, &network_count, NETWORK_WIFI_SCAN_DEFAULT_TIMEOUT_MS);
    if (scan_result != NETWORK_WIFI_SCAN_OK) {
        free(networks);

        const char *status = "503 Service Unavailable";
        const char *message = "Wi-Fi scan failed";
        if (scan_result == NETWORK_WIFI_SCAN_ERR_BUSY) {
            status = "409 Conflict";
            message = "Wi-Fi scan busy";
        } else if (scan_result == NETWORK_WIFI_SCAN_ERR_TIMEOUT) {
            status = "504 Gateway Timeout";
            message = "Wi-Fi scan timed out";
        }

        char response[96];
        snprintf(response, sizeof(response),
                 "{\"error\":\"%s\",\"code\":%d}", message, scan_result);
        httpd_resp_set_status(req, status);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
    }

    qsort(networks, network_count, sizeof(*networks), compare_ap_rssi);

    cJSON *root = cJSON_CreateObject();
    cJSON *items = root != NULL ? cJSON_AddArrayToObject(root, "networks") : NULL;
    if (root == NULL || items == NULL) {
        free(networks);
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Failed to create scan response");
    }

    uint16_t visible_count = 0;
    for (uint16_t i = 0; i < network_count; i++) {
        size_t ssid_length = strnlen((const char *)networks[i].ssid,
                                     sizeof(networks[i].ssid));
        if (ssid_length == 0) {
            continue;
        }

        char ssid[sizeof(networks[i].ssid)];
        memcpy(ssid, networks[i].ssid, ssid_length);
        ssid[ssid_length] = '\0';

        cJSON *item = cJSON_CreateObject();
        if (item == NULL) {
            continue;
        }
        cJSON_AddStringToObject(item, "ssid", ssid);
        cJSON_AddNumberToObject(item, "rssi", networks[i].rssi);
        cJSON_AddNumberToObject(item, "channel", networks[i].primary);
        cJSON_AddBoolToObject(item, "secure",
                              networks[i].authmode != WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(items, item);
        visible_count++;
    }
    free(networks);

    cJSON_AddNumberToObject(root, "count", visible_count);
    char *response = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (response == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Failed to format scan response");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
    cJSON_free(response);
    return err;
}

int app_web_config_start(void)
{
    app_web_config_main();
    return server != NULL ? 0 : -1;
}

void app_web_config_main(void)
{
    if (server != NULL) {
        ESP_LOGW("app_web", "HTTP server is already running");
        return;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 6;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE("app_web", "Failed to start HTTP server: %s", esp_err_to_name(err));
        return;
    }

    httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_get_handler,
        .user_ctx = NULL
    };
    httpd_uri_t config_uri = {
        .uri = "/config",
        .method = HTTP_GET,
        .handler = config_get_handler,
        .user_ctx = NULL
    };
    httpd_uri_t status_uri = {
        .uri = "/status",
        .method = HTTP_GET,
        .handler = status_get_handler,
        .user_ctx = NULL
    };
    httpd_uri_t config_post_uri = {
        .uri = "/config",
        .method = HTTP_POST,
        .handler = config_post_handler,
        .user_ctx = NULL
    };
    httpd_uri_t scan_uri = {
        .uri = "/scan",
        .method = HTTP_GET,
        .handler = scan_get_handler,
        .user_ctx = NULL
    };

    err = httpd_register_uri_handler(server, &root_uri);
    if (err != ESP_OK) {
        ESP_LOGE("app_web", "Failed to register root URI handler: %s",
                 esp_err_to_name(err));
    } else {
        err = httpd_register_uri_handler(server, &config_uri);
        if (err != ESP_OK) {
            ESP_LOGE("app_web", "Failed to register configuration URI handler: %s",
                     esp_err_to_name(err));
        }
    }
    if (err == ESP_OK) {
        err = httpd_register_uri_handler(server, &status_uri);
        if (err != ESP_OK) {
            ESP_LOGE("app_web", "Failed to register status URI handler: %s",
                     esp_err_to_name(err));
        }
    }
    if (err == ESP_OK) {
        err = httpd_register_uri_handler(server, &config_post_uri);
        if (err != ESP_OK) {
            ESP_LOGE("app_web", "Failed to register config POST handler: %s",
                     esp_err_to_name(err));
        }
    }
    if (err == ESP_OK) {
        err = httpd_register_uri_handler(server, &scan_uri);
        if (err != ESP_OK) {
            ESP_LOGE("app_web", "Failed to register scan URI handler: %s",
                     esp_err_to_name(err));
        }
    }

    if (err != ESP_OK) {
        httpd_stop(server);
        server = NULL;
        return;
    }

    ESP_LOGI("app_web", "HTTP server started on port %d", config.server_port);
}

static void app_web_config_task(void *pvParam)
{
    (void)pvParam;

    app_web_config_main();
    vTaskDelete(NULL);
}
