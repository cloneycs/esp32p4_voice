/* Blink Example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "led_strip.h"
#include "sdkconfig.h"

#include "audio.h"
#include "vad.h"
#include "network.h"

#include "app_audio.h"
#include "app_web.h"
#include "app_mainctrl.h"

static const char *TAG = "example";

static bool s_led_state = false;

void app_main(void)
{
    ESP_ERROR_CHECK(audio_init());

    // The TCP/IP stack must be ready before HTTP or WebSocket tasks use sockets.
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    network_init();
    app_web_init();
    ESP_ERROR_CHECK(app_audio_init());
    ESP_ERROR_CHECK(vad_init());
    app_mainctrl_init();
    while (1) {
        // ESP_LOGI(TAG, "Turning the LED %s!", s_led_state == true ? "ON" : "OFF");
        // s_led_state = !s_led_state;
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
}
