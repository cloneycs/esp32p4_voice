#include "app_mainctrl.h"

#include "spiffs.h"
#include "app_audio.h"
#include "app_wav_play.h"
#include "app_web.h"
#include "vad.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#define APP_MAINCTRL_TASK_STACK_SIZE (8 * 1024)
#define APP_MAINCTRL_WAV_PATH "/spiffs/initialized.wav"

static app_mainctrl_state_t app_mainctrl_state = APP_MAINCTRL_STATE_NONE;
static bool wav_playback_started = false;

static char ssid[33] = {0};
static char password[65] = {0};

static void app_mainctrl_task(void *pvParam)
{
    (void)pvParam;

    while (1) {
        switch (app_mainctrl_state) {
            case APP_MAINCTRL_STATE_NONE:
                if (spiffs_init() != ESP_OK) {
                    ESP_LOGE("app_mainctrl", "Failed to initialize SPIFFS");
                    app_mainctrl_state = APP_MAINCTRL_STATE_IDLE;
                    break;
                }
                app_mainctrl_state = APP_MAINCTRL_STATE_START;
                break;

            case APP_MAINCTRL_STATE_START:
                if (!wav_playback_started) {
                    esp_err_t ret = app_wav_play_start(APP_MAINCTRL_WAV_PATH);
                    if (ret != ESP_OK) {
                        ESP_LOGE("app_mainctrl", "Initial WAV playback failed: %s",
                                 esp_err_to_name(ret));
                        app_mainctrl_state = APP_MAINCTRL_STATE_CHECK_CONFIG;
                        break;
                    }
                    vad_set_hold(1); // Pause VAD detection during initial playback
                    wav_playback_started = true;
                    break;
                }

                app_wav_play_state_t play_state = app_wav_play_get_state();
                if (play_state == APP_WAV_PLAY_STATE_PLAYING) {
                    break;
                }

                if (play_state == APP_WAV_PLAY_STATE_COMPLETED) {
                    ESP_LOGI("app_mainctrl", "Initial WAV playback completed");
                } else {
                    ESP_LOGE("app_mainctrl", "Initial WAV playback error: %s",
                             esp_err_to_name(app_wav_play_get_error()));
                }

                vad_set_hold(0); // Resume VAD detection after initial playback
                wav_playback_started = false;
                app_mainctrl_state = APP_MAINCTRL_STATE_CHECK_CONFIG;
                break;

            case APP_MAINCTRL_STATE_CHECK_CONFIG:
                if (!wav_playback_started)
                {
                    if (app_web_check_config() == 0) {
                        app_mainctrl_state = APP_MAINCTRL_STATE_CONNECT_WIFI;
                        break;
                    } else {
                        ESP_LOGE("app_mainctrl", "Configuration check failed");
                        vTaskDelay(5000 / portTICK_PERIOD_MS);
                        esp_err_t ret = app_wav_play_start("/spiffs/networkconfig.wav");
                        if (ret != ESP_OK) {
                            ESP_LOGE("app_mainctrl", "CONFIG WAV playback failed: %s",
                                    esp_err_to_name(ret));
                            app_mainctrl_state = APP_MAINCTRL_STATE_IDLE;
                            break;
                        }
                        vad_set_hold(1); // Pause VAD detection during CONFIG playback
                        wav_playback_started = true;
                    }
                }
                else
                {
                    app_wav_play_state_t play_state = app_wav_play_get_state();
                    if (play_state == APP_WAV_PLAY_STATE_PLAYING) {
                        break;
                    }

                    if (play_state == APP_WAV_PLAY_STATE_COMPLETED) {
                        ESP_LOGI("app_mainctrl", "CONFIG WAV playback completed");
                    } else {
                        ESP_LOGE("app_mainctrl", "CONFIG WAV playback error: %s",
                                 esp_err_to_name(app_wav_play_get_error()));
                    }

                    vad_set_hold(0); // Resume VAD detection after CONFIG playback
                    app_mainctrl_state = APP_MAINCTRL_STATE_IDLE;
                    wav_playback_started = false;
                }
                
                // Check configuration state
                break;
            case APP_MAINCTRL_STATE_CONNECT_WIFI:
                // Get Wi-Fi credentials from configuration
                if (app_web_config_get(ssid, sizeof(ssid), password, sizeof(password)) == 0) {
                    // Attempt to connect to Wi-Fi
                    if (app_web_wifi_connect_start(ssid, password)) {
                        app_mainctrl_state = APP_MAINCTRL_STATE_WAIT_FOR_WIFI_CONNECTION;
                    } else {
                        ESP_LOGE("app_mainctrl", "Failed to connect to Wi-Fi");
                        app_mainctrl_state = APP_MAINCTRL_STATE_IDLE;
                    }
                } else {
                    ESP_LOGE("app_mainctrl", "Failed to retrieve Wi-Fi configuration");
                    app_mainctrl_state = APP_MAINCTRL_STATE_IDLE;
                }
                break;
            case APP_MAINCTRL_STATE_WAIT_FOR_WIFI_CONNECTION:
                // Wait for Wi-Fi connection state
                if (app_web_wifi_is_connected()) {
                    ESP_LOGI("app_mainctrl", "Wi-Fi connected successfully");
                    app_mainctrl_state = APP_MAINCTRL_STATE_CONNECT_WEBSOCKET;
                }
                break;
            case APP_MAINCTRL_STATE_CONNECT_WEBSOCKET:
                if (!app_web_wifi_is_connected()) {
                    app_mainctrl_state = APP_MAINCTRL_STATE_WAIT_FOR_WIFI_CONNECTION;
                } else if (app_web_websocket_connect_start()) {
                    ESP_LOGI("app_mainctrl", "Waiting for WebSocket connection");
                    app_mainctrl_state = APP_MAINCTRL_STATE_WAIT_FOR_WEBSOCKET_CONNECTION;
                } else {
                    ESP_LOGW("app_mainctrl", "WebSocket start failed, retrying");
                }
                break;
            case APP_MAINCTRL_STATE_WAIT_FOR_WEBSOCKET_CONNECTION:
                if (app_web_is_websocket_connected()) {
                    ESP_LOGI("app_mainctrl", "WebSocket connected successfully");
                    app_mainctrl_state = APP_MAINCTRL_STATE_IDLE;
                } else if (!app_web_wifi_is_connected()) {
                    ESP_LOGW("app_mainctrl", "WiFi disconnected while waiting for WebSocket");
                    app_mainctrl_state = APP_MAINCTRL_STATE_WAIT_FOR_WIFI_CONNECTION;
                }
                break;
            case APP_MAINCTRL_STATE_RUNNING:
                if (!app_web_wifi_is_connected()) {
                    ESP_LOGW("app_mainctrl", "WiFi disconnected");
                    app_mainctrl_state = APP_MAINCTRL_STATE_WAIT_FOR_WIFI_CONNECTION;
                } else if (!app_web_is_websocket_connected()) {
                    ESP_LOGW("app_mainctrl", "WebSocket disconnected, waiting for reconnect");
                    app_mainctrl_state = APP_MAINCTRL_STATE_WAIT_FOR_WEBSOCKET_CONNECTION;
                }
                break;
            case APP_MAINCTRL_STATE_IDLE:
                if (!app_web_wifi_is_connected() ||
                    !app_web_is_websocket_connected()) {
                    app_audio_set_vad_data_enabled(false);
                    break;
                }

                app_audio_set_vad_data_enabled(true);
                break;
            case APP_MAINCTRL_STATE_STOPPED:
                // Stopped state, cleanup or shutdown tasks
                break;
            default:
                break;
        }
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
}

void app_mainctrl_init(void)
{
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    BaseType_t result = xTaskCreatePinnedToCoreWithCaps(
        &app_mainctrl_task, "app_mainctrl", APP_MAINCTRL_TASK_STACK_SIZE,
        NULL, 4, NULL, 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    BaseType_t result = xTaskCreatePinnedToCore(
        &app_mainctrl_task, "app_mainctrl", APP_MAINCTRL_TASK_STACK_SIZE,
        NULL, 4, NULL, 0);
#endif
    if (result != pdPASS) {
        ESP_LOGE("app_mainctrl", "Failed to create task");
    }
}
