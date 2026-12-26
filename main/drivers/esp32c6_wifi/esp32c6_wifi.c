#include "esp32c6_wifi.h"

#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "esp_system.h"

#define WIFI_AP_INFO_LIST_SIZE 20

EventGroupHandle_t wifi_event_group;

static const char *TAG = "esp32c6_wifi";
static int s_retry_num = 0;
static esp32c6_wifi_event_t wifi_event = ESP32C6_WIFI_EVENT_NONE;

static wifi_ap_record_t ap_info_list[WIFI_AP_INFO_LIST_SIZE];
static uint16_t ap_info_count = 0;

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        wifi_event = ESP32C6_WIFI_EVENT_START;
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        wifi_event = ESP32C6_WIFI_EVENT_DISCONNECTED;
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        if (s_retry_num < 5)
        {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGI(TAG, "retry to connect to the AP");
        }
        else
        {
            xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
        }
        ESP_LOGI(TAG, "connect to the AP fail");
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED)
    {
        wifi_event = ESP32C6_WIFI_EVENT_CONNECTED;
        ESP_LOGI(TAG, "connected to the AP");
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        wifi_event = ESP32C6_WIFI_EVENT_GOT_IP;
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupClearBits(wifi_event_group, WIFI_FAIL_BIT);
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE)
    {
        wifi_event = ESP32C6_WIFI_EVENT_SCAN_DONE;
        // Number is an input capacity before the call and the actual
        // result count after the call.
        ap_info_count = WIFI_AP_INFO_LIST_SIZE;
        esp_err_t err = esp_wifi_scan_get_ap_records(&ap_info_count, ap_info_list);
        if (err != ESP_OK) {
            ap_info_count = 0;
            ESP_LOGE(TAG, "Failed to get scan results: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "scan done, found %d access points", ap_info_count);
        }
        xEventGroupSetBits(wifi_event_group, WIFI_SCAN_DONE_BIT);
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP)
    {
        wifi_event = ESP32C6_WIFI_EVENT_DISCONNECTED;
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        ESP_LOGI(TAG, "lost ip");
    }
}

void esp32c6_wifi_init(void)
{
    wifi_event_group = xEventGroupCreate();

    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_got_ip));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));

    wifi_config_t ap_config = {
        .ap = {
            .ssid = "VoiceAssistant_AP",
            .ssid_len = strlen("VoiceAssistant_AP"),
            .channel = 1,
            .password = "12345678",
            .max_connection = 4,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));

    ESP_ERROR_CHECK(esp_wifi_start());
    /*
     * The default WIFI_PS_MIN_MODEM sleep lets the station miss or delay
     * inbound packets until a later beacon. Some APs buffer SYN-ACK and ARP
     * replies poorly, which makes TCP connections time out even though the
     * link reports that it is connected. This device is mains powered, so keep
     * the station radio awake for reliable WebSocket traffic.
     */
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps_err == ESP_OK) {
        ESP_LOGI(TAG, "WiFi power save disabled");
    } else {
        ESP_LOGW(TAG, "Failed to disable WiFi power save: %s", esp_err_to_name(ps_err));
    }
    ESP_LOGI(TAG, "wifi_init finished.");
}

void esp32c6_wifi_connect(uint8_t *ssid, uint8_t *password)
{
    static wifi_config_t wifi_config = {
        .sta = {
            .ssid = {0},
            .password = {0},
        },
    };
    s_retry_num = 0;
    xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    strncpy((char *)wifi_config.sta.ssid, (const char *)ssid, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, (const char *)password, sizeof(wifi_config.sta.password) - 1);

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_connect());
    ESP_LOGI(TAG, "Connecting to WiFi SSID: %s", wifi_config.sta.ssid);
}

void esp32c6_wifi_disconnect(void)
{
    ESP_ERROR_CHECK(esp_wifi_disconnect());
    // ESP_ERROR_CHECK(esp_wifi_stop());
    ESP_LOGI(TAG, "Disconnected from WiFi");
}

esp_err_t esp32c6_wifi_scan_start(void)
{
    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = {
            .active = {
                .min = 100,
                .max = 300
            }
        },
    };
    esp_err_t err = esp_wifi_scan_start(&scan_config, false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WiFi scan: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "Started WiFi scan");
    return ESP_OK;
}

int esp32c6_wifi_get_scan_results(wifi_ap_record_t *ap_list, uint16_t *ap_count)
{
    if (ap_list == NULL || ap_count == NULL)
    {
        return -1; // Invalid parameters
    }

    if (*ap_count < ap_info_count)
    {
        return -2; // Provided buffer is too small
    }

    memcpy(ap_list, ap_info_list, sizeof(wifi_ap_record_t) * ap_info_count);
    *ap_count = ap_info_count;

    return 0; // Success
}

esp32c6_wifi_event_t esp32c6_wifi_get_event(void)
{
    esp32c6_wifi_event_t event = wifi_event;
    wifi_event = ESP32C6_WIFI_EVENT_NONE; // Reset the event after reading
    return event;
}
