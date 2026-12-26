#include "vad.h"

#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_afe_config.h"

#include "esp_afe_sr_models.h"
#include "esp_mn_models.h"
#include "model_path.h"
#include "esp_mn_speech_commands.h"

#include "esp_heap_caps.h"

#include "audio.h"
#include <string.h>

static const char *TAG = "app_sr";

static const esp_afe_sr_iface_t *afe_handle     = NULL;
static srmodel_list_t           *models         = NULL;
static vad_audio_callback_t      audio_callback = NULL;
static void                     *audio_callback_ctx = NULL;

EXT_RAM_BSS_ATTR static uint8_t vad_detect_buffer[1024 * 512]; 
static int vad_detect_hold = 0; // 语音检测暂停标志
static int vad_detect_buffer_size = 0; // 语音检测缓冲区大小

static void notify_vad_audio(const void *data, int len)
{
    if (audio_callback != NULL && data != NULL && len > 0) {
        audio_callback((const uint8_t *)data, (size_t)len, audio_callback_ctx);
    }
}

static int append_vad_audio(int vad_detect_index, const void *data, int len)
{
    if (data == NULL || len <= 0) {
        return vad_detect_index;
    }

    int available = (int)sizeof(vad_detect_buffer) - vad_detect_index;
    int copy_len = len < available ? len : available;
    if (copy_len > 0) {
        memcpy(vad_detect_buffer + vad_detect_index, data, copy_len);
        vad_detect_index += copy_len;
    }

    if (copy_len < len) {
        ESP_LOGW(TAG, "VAD playback buffer full, dropped %d bytes", len - copy_len);
    }
    return vad_detect_index;
}

/* Processing Task */
static void audio_feed_task(void *pvParam)
{
    size_t bytes_read = 0;
    esp_err_t ret = ESP_OK;
    esp_afe_sr_data_t *afe_data = (esp_afe_sr_data_t *) pvParam;
    int audio_chunksize = afe_handle->get_feed_chunksize(afe_data);// 获取单帧数据大小
    ESP_LOGI(TAG, "audio_chunksize=%d, feed_channel=%d", audio_chunksize, 1);
 
    int16_t *audio_buffer = heap_caps_malloc(audio_chunksize * sizeof(int16_t) * 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (NULL == audio_buffer) {
        esp_system_abort("No mem for audio buffer");
    }
 
    while (true) {
        if (vad_detect_hold == 1) {
            vTaskDelay(pdMS_TO_TICKS(10)); // 等待一段时间，避免频繁检测
            continue;
        }

        ret = audio_read((uint8_t *)audio_buffer, audio_chunksize * 1 * sizeof(int16_t), &bytes_read, portMAX_DELAY);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to read audio data");
            continue;
        }

        afe_handle->feed(afe_data, audio_buffer);
        vTaskDelay(pdMS_TO_TICKS(1)); 
    }
 
    afe_handle->destroy(afe_data);
    vTaskDelete(NULL);
}
 
// 音频检测任务
static void audio_detect_task(void *pvParam)
{
    esp_afe_sr_data_t *afe_data = (esp_afe_sr_data_t *) pvParam;
    int detect_flag = 0;
    int vad_detect_index = 0;

    while (true) {
        if (vad_detect_hold == 1) {
            vTaskDelay(pdMS_TO_TICKS(10)); // 等待一段时间，避免频繁检测
            continue;
        }

        afe_fetch_result_t *res = afe_handle->fetch(afe_data);

        if (res->vad_cache_size > 0 && res->vad_state != VAD_SILENCE) {
            vad_detect_index = 0; // Reset index for new VAD cache
            printf("vad cache size: %d\n", res->vad_cache_size);
            vad_detect_index = append_vad_audio(vad_detect_index, res->vad_cache,
                                                res->vad_cache_size);
            notify_vad_audio(res->vad_cache, res->vad_cache_size);
        }
        if (res->vad_state != VAD_SILENCE) {
            if (!detect_flag) {
                detect_flag = 1;
                printf("vad state: speech detected\n");
            }
            vad_detect_index = append_vad_audio(vad_detect_index, res->data, res->data_size);
            notify_vad_audio(res->data, res->data_size);
        }
        else
        {
            if (detect_flag == 1)
            {
                vad_detect_buffer_size = vad_detect_index;
                vad_detect_index = 0; // Reset index for next detection
                printf("vad state: silence detected, vad_detect_buffer_size: %d\n", vad_detect_buffer_size);
            }
            detect_flag = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(1)); 
    }
 
    afe_handle->destroy(afe_data);
    vTaskDelete(NULL);
}

esp_err_t vad_register_audio_callback(vad_audio_callback_t callback, void *user_ctx)
{
    audio_callback = callback;
    audio_callback_ctx = user_ctx;
    return ESP_OK;
}

esp_err_t vad_init(void)
{
    models = esp_srmodel_init("model");

    // 新增：检查models是否初始化成功
    if (models == NULL) {
        ESP_LOGE(TAG, "Failed to initialize models from 'model' path");
        return ESP_FAIL;
    }
 
    // 新增：打印所有加载的模型名称，确认是否有唤醒词模型（通常以"wn"开头）
    for (int i = 0; i < models->num; i++) {
        ESP_LOGI(TAG, "Loaded model: %s", models->model_name[i]);
    }


    afe_config_t *afe_config = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    afe_config->wakenet_init = false;
    afe_config->aec_init = false;
    afe_config_print(afe_config); // print all configurations
    afe_handle = esp_afe_handle_from_config(afe_config);
 
    // 新增：VAD（语音活动检测）：优化参数过滤短时噪声
    afe_config->vad_init = true;
    afe_config->vad_mode = VAD_MODE_2; // 中等灵敏度
    afe_config->vad_model_name = NULL; // 使用默认WebRTC VAD
    afe_config->vad_min_speech_ms = 200; // 最小语音持续200ms（过滤敲击声等）
    afe_config->vad_min_noise_ms = 800; // 最小噪声持续800ms
    afe_config->vad_delay_ms = 128;
    afe_config->vad_mute_playback = false;
    afe_config->vad_enable_channel_trigger = false;
 
    // 新增：AGC（自动增益控制）：平衡音量，避免噪声放大
    afe_config->agc_init = true;
    afe_config->agc_mode = AFE_AGC_MODE_WEBRTC; // 适配唤醒场景
    afe_config->agc_compression_gain_db = 10; // 适度增益（10dB）
    afe_config->agc_target_level_dbfs = -8; // 目标电平-8dBFS
    
    afe_config->se_init = false; // 初始化语音增强模块
    afe_config->ns_init = false;
    afe_config->ns_model_name = "ns_model"; // 设置噪声抑制模型名称
    afe_config->afe_ns_mode = AFE_NS_MODE_NET; // 高性能模式

    afe_config->afe_ringbuf_size = 100;  // 从50帧增至100帧（根据内存情况可调整至200）
 
    // 使用这个AFE的配置结构体创建AFE数据对象afe_data，可以用来保存AFE相关的所有状态信息
    esp_afe_sr_data_t *afe_data = afe_handle->create_from_config(afe_config);
    afe_config_free(afe_config); // 释放配置结构体占用的内存

    xTaskCreatePinnedToCore(&audio_feed_task, "afe_feed", 8 * 1024, (void*)afe_data, 5, NULL, 0);
    xTaskCreatePinnedToCore(&audio_detect_task, "afe_fetch", 4 * 1024, (void*)afe_data, 5, NULL, 1);
    return ESP_OK;
}

void vad_set_hold(int hold)
{
    vad_detect_hold = hold;
    if (hold) {
        ESP_LOGI(TAG, "VAD detection paused");
    } else {
        ESP_LOGI(TAG, "VAD detection resumed");
    }
}