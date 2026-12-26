#include "app_audio.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "app_web.h"
#include "audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "vad.h"

#define AUDIO_SEND_QUEUE_LENGTH  12
#define AUDIO_SEND_CHUNK_BYTES   4096
#define AUDIO_SEND_POOL_BYTES    (AUDIO_SEND_QUEUE_LENGTH * AUDIO_SEND_CHUNK_BYTES)
#define AUDIO_SEND_TASK_STACK    (6 * 1024)
#define AUDIO_SEND_MEMORY_CAPS   (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define AUDIO_PLAY_TASK_STACK    4096
#define AUDIO_PLAY_CHUNK_BYTES   1024
#define AUDIO_PLAY_COPY_BYTES    4096

/*
 * Audio upload buffers are accessed only by the CPU.  Keep them in PSRAM so
 * Wi-Fi/LwIP and esp_websocket_client retain the scarce internal heap for DMA
 * and network buffers.  Payload data is copied into the WebSocket TX buffer
 * before the transport writes it.
 */
EXT_RAM_BSS_ATTR static uint8_t audio_send_pool[AUDIO_SEND_POOL_BYTES];
EXT_RAM_BSS_ATTR static uint8_t audio_play_buffer[1024 * 512];
static app_audio_play_state_t audio_play_state = APP_AUDIO_PLAY_STATE_IDLE;
static const uint8_t *audio_play_source = NULL;
static size_t audio_play_source_len = 0;
static size_t audio_play_source_offset = 0;
static size_t audio_play_read_pos = 0;
static size_t audio_play_write_pos = 0;
static size_t audio_play_queued_bytes = 0;
static esp_err_t audio_play_last_error = ESP_OK;

static SemaphoreHandle_t audio_play_lock = NULL;
static SemaphoreHandle_t audio_play_data_ready = NULL;

typedef struct {
    uint8_t slot;
    size_t len;
} audio_ws_chunk_t;

static const char *TAG = "app_audio";
static QueueHandle_t audio_send_queue = NULL;
static QueueHandle_t audio_send_free_slots = NULL;
static TaskHandle_t audio_send_task_handle = NULL;
static volatile bool vad_data_enabled = false;
static uint32_t dropped_chunks = 0;

static uint32_t drop_audio_chunk(const char *reason)
{
    uint32_t dropped = __atomic_add_fetch(&dropped_chunks, 1U, __ATOMIC_RELAXED);
    if (dropped == 1 || (dropped % 50) == 0) {
        ESP_LOGW(TAG, "Dropped audio frames: %lu (%s)", (unsigned long)dropped, reason);
    }
    return dropped;
}

static uint8_t *audio_send_slot_data(uint8_t slot)
{
    return &audio_send_pool[(size_t)slot * AUDIO_SEND_CHUNK_BYTES];
}

static void release_audio_send_slot(uint8_t slot)
{
    if (xQueueSend(audio_send_free_slots, &slot, 0) != pdPASS) {
        ESP_LOGE(TAG, "Audio send pool slot accounting error");
    }
}

static void log_send_failure(const char *reason)
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGW(TAG,
             "%s; internal heap free=%u, largest=%u",
             reason,
             (unsigned int)heap_caps_get_free_size(caps),
             (unsigned int)heap_caps_get_largest_free_block(caps));
}

static void vad_audio_ready(const uint8_t *data, size_t len, void *user_ctx)
{
    (void)user_ctx;

    if (!vad_data_enabled || audio_send_queue == NULL ||
        audio_send_free_slots == NULL ||
        data == NULL || len == 0) {
        return;
    }

    while (len > 0 && vad_data_enabled) {
        size_t chunk_len = len > AUDIO_SEND_CHUNK_BYTES ? AUDIO_SEND_CHUNK_BYTES : len;
        uint8_t slot = 0;
        if (xQueueReceive(audio_send_free_slots, &slot, 0) != pdPASS) {
            drop_audio_chunk("bounded queue full");
            break;
        }

        memcpy(audio_send_slot_data(slot), data, chunk_len);
        audio_ws_chunk_t chunk = {
            .slot = slot,
            .len = chunk_len,
        };
        if (!vad_data_enabled ||
            xQueueSend(audio_send_queue, &chunk, 0) != pdPASS) {
            release_audio_send_slot(slot);
            if (vad_data_enabled) {
                drop_audio_chunk("queue full");
            }
            break;
        }

        data += chunk_len;
        len -= chunk_len;
    }
}

static void clear_pending_vad_data(void)
{
    if (audio_send_queue == NULL) {
        return;
    }

    audio_ws_chunk_t chunk;
    while (xQueueReceive(audio_send_queue, &chunk, 0) == pdPASS) {
        release_audio_send_slot(chunk.slot);
    }
}

void app_audio_set_vad_data_enabled(bool enabled)
{
    if (vad_data_enabled == enabled) {
        return;
    }

    vad_data_enabled = enabled;
    if (!enabled) {
        clear_pending_vad_data();
    }
}

/*
 * WebSocket writes can block until the network timeout expires.  Run them in
 * this worker so neither the VAD callback nor the main controller ever waits
 * on the network.  A slow or disconnected network fills the bounded queue;
 * excess frames are then dropped while memory usage remains constant.
 */
static void audio_send_task(void *pvParam)
{
    (void)pvParam;

    while (true) {
        audio_ws_chunk_t chunk;
        if (xQueueReceive(audio_send_queue, &chunk, pdMS_TO_TICKS(100)) != pdPASS) {
            continue;
        }

        if (vad_data_enabled && app_web_is_websocket_connected()) {
            int sent = app_web_send_binary(audio_send_slot_data(chunk.slot), chunk.len);
            uint32_t dropped = 0;
            if (sent < 0) {
                dropped = drop_audio_chunk("websocket send failed");
            } else if ((size_t)sent != chunk.len) {
                dropped = drop_audio_chunk(sent == 0 ? "websocket send timeout" :
                                                     "partial websocket send");
            }
            if (dropped == 1 || (dropped != 0 && (dropped % 50) == 0)) {
                log_send_failure(sent < 0 ? "WebSocket send failed" :
                                  sent == 0 ? "WebSocket send timed out" :
                                              "WebSocket send was incomplete");
            }
        }

        release_audio_send_slot(chunk.slot);
    }
}

// Output audio data
static void audio_play_task(void *pvParam)
{
    (void)pvParam;

    while (true) {
        const uint8_t *write_data = NULL;
        size_t write_len = 0;

        xSemaphoreTake(audio_play_lock, portMAX_DELAY);

        if (audio_play_state != APP_AUDIO_PLAY_STATE_PLAYING) {
            xSemaphoreGive(audio_play_lock);
            xSemaphoreTake(audio_play_data_ready, portMAX_DELAY);
            continue;
        }

        // Move data from the caller's immutable source into the fixed ring buffer.
        if (audio_play_source_offset < audio_play_source_len &&
            audio_play_queued_bytes < sizeof(audio_play_buffer)) {
            size_t available = sizeof(audio_play_buffer) - audio_play_queued_bytes;
            size_t contiguous = sizeof(audio_play_buffer) - audio_play_write_pos;
            size_t copy_len = audio_play_source_len - audio_play_source_offset;
            if (copy_len > AUDIO_PLAY_COPY_BYTES) {
                copy_len = AUDIO_PLAY_COPY_BYTES;
            }
            if (copy_len > available) {
                copy_len = available;
            }
            if (copy_len > contiguous) {
                copy_len = contiguous;
            }

            memcpy(audio_play_buffer + audio_play_write_pos,
                   audio_play_source + audio_play_source_offset, copy_len);
            audio_play_write_pos += copy_len;
            if (audio_play_write_pos == sizeof(audio_play_buffer)) {
                audio_play_write_pos = 0;
            }
            audio_play_queued_bytes += copy_len;
            audio_play_source_offset += copy_len;
        }

        if (audio_play_queued_bytes > 0) {
            write_data = audio_play_buffer + audio_play_read_pos;
            write_len = audio_play_queued_bytes;
            if (write_len > AUDIO_PLAY_CHUNK_BYTES) {
                write_len = AUDIO_PLAY_CHUNK_BYTES;
            }
            size_t contiguous = sizeof(audio_play_buffer) - audio_play_read_pos;
            if (write_len > contiguous) {
                write_len = contiguous;
            }
        } else if (audio_play_source_offset == audio_play_source_len) {
            audio_play_source = NULL;
            audio_play_source_len = 0;
            audio_play_source_offset = 0;
            audio_play_state = APP_AUDIO_PLAY_STATE_COMPLETED;
            xSemaphoreGive(audio_play_lock);
            ESP_LOGI(TAG, "Audio playback completed");
            continue;
        }

        xSemaphoreGive(audio_play_lock);

        if (write_data != NULL) {
            size_t bytes_written = 0;
            esp_err_t ret = audio_write(write_data, write_len, &bytes_written,
                                        pdMS_TO_TICKS(1000));

            xSemaphoreTake(audio_play_lock, portMAX_DELAY);
            if (ret == ESP_OK && bytes_written > 0 && bytes_written <= write_len) {
                audio_play_read_pos += bytes_written;
                if (audio_play_read_pos == sizeof(audio_play_buffer)) {
                    audio_play_read_pos = 0;
                }
                audio_play_queued_bytes -= bytes_written;
            } else {
                if (ret == ESP_OK) {
                    ret = ESP_ERR_INVALID_SIZE;
                }
                audio_play_last_error = ret;
                audio_play_queued_bytes = 0;
                audio_play_source = NULL;
                audio_play_source_len = 0;
                audio_play_source_offset = 0;
                audio_play_state = APP_AUDIO_PLAY_STATE_ERROR;
            }
            xSemaphoreGive(audio_play_lock);

            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Failed to write audio data: %s", esp_err_to_name(ret));
            }
        }
    }

    vTaskDelete(NULL);
}

static void audio_play_release_resources(void)
{
    if (audio_play_data_ready != NULL) {
        vSemaphoreDelete(audio_play_data_ready);
        audio_play_data_ready = NULL;
    }
    if (audio_play_lock != NULL) {
        vSemaphoreDelete(audio_play_lock);
        audio_play_lock = NULL;
    }
}

esp_err_t app_audio_play(const uint8_t *data, size_t len)
{
    if (data == NULL && len != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len == 0) {
        return ESP_OK;
    }
    if (audio_play_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(audio_play_lock, 0) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (audio_play_state == APP_AUDIO_PLAY_STATE_PLAYING) {
        xSemaphoreGive(audio_play_lock);
        return ESP_ERR_INVALID_STATE;
    }

    audio_play_read_pos = 0;
    audio_play_write_pos = 0;
    audio_play_queued_bytes = 0;
    audio_play_source = data;
    audio_play_source_len = len;
    audio_play_source_offset = 0;
    audio_play_last_error = ESP_OK;
    audio_play_state = APP_AUDIO_PLAY_STATE_PLAYING;
    xSemaphoreGive(audio_play_data_ready);
    xSemaphoreGive(audio_play_lock);

    ESP_LOGI(TAG, "Audio playback started: %u bytes", (unsigned int)len);
    return ESP_OK;
}

app_audio_play_state_t app_audio_get_play_state(void)
{
    if (audio_play_lock == NULL) {
        return APP_AUDIO_PLAY_STATE_IDLE;
    }

    xSemaphoreTake(audio_play_lock, portMAX_DELAY);
    app_audio_play_state_t state = audio_play_state;
    xSemaphoreGive(audio_play_lock);
    return state;
}

esp_err_t app_audio_get_play_error(void)
{
    if (audio_play_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(audio_play_lock, portMAX_DELAY);
    esp_err_t error = audio_play_last_error;
    xSemaphoreGive(audio_play_lock);
    return error;
}

esp_err_t app_audio_init(void)
{
    if (audio_send_queue != NULL) {
        return ESP_OK;
    }

    audio_send_queue = xQueueCreateWithCaps(
        AUDIO_SEND_QUEUE_LENGTH, sizeof(audio_ws_chunk_t), AUDIO_SEND_MEMORY_CAPS);
    audio_send_free_slots = xQueueCreateWithCaps(
        AUDIO_SEND_QUEUE_LENGTH, sizeof(uint8_t), AUDIO_SEND_MEMORY_CAPS);
    if (audio_send_queue == NULL || audio_send_free_slots == NULL) {
        ESP_LOGE(TAG, "Failed to create audio send queues");
        if (audio_send_queue != NULL) {
            vQueueDeleteWithCaps(audio_send_queue);
            audio_send_queue = NULL;
        }
        if (audio_send_free_slots != NULL) {
            vQueueDeleteWithCaps(audio_send_free_slots);
            audio_send_free_slots = NULL;
        }
        return ESP_ERR_NO_MEM;
    }

    for (uint8_t slot = 0; slot < AUDIO_SEND_QUEUE_LENGTH; slot++) {
        if (xQueueSend(audio_send_free_slots, &slot, 0) != pdPASS) {
            ESP_LOGE(TAG, "Failed to initialize audio send pool");
            vQueueDeleteWithCaps(audio_send_free_slots);
            audio_send_free_slots = NULL;
            vQueueDeleteWithCaps(audio_send_queue);
            audio_send_queue = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t ret = vad_register_audio_callback(vad_audio_ready, NULL);
    if (ret != ESP_OK) {
        vQueueDeleteWithCaps(audio_send_free_slots);
        audio_send_free_slots = NULL;
        vQueueDeleteWithCaps(audio_send_queue);
        audio_send_queue = NULL;
        return ret;
    }

    audio_play_lock = xSemaphoreCreateMutex();
    audio_play_data_ready = xSemaphoreCreateBinary();
    if (audio_play_lock == NULL || audio_play_data_ready == NULL) {
        ESP_LOGE(TAG, "Failed to create audio playback synchronization objects");
        audio_play_release_resources();
        vad_register_audio_callback(NULL, NULL);
        vQueueDeleteWithCaps(audio_send_free_slots);
        audio_send_free_slots = NULL;
        vQueueDeleteWithCaps(audio_send_queue);
        audio_send_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCoreWithCaps(
            audio_send_task, "audio_send", AUDIO_SEND_TASK_STACK, NULL, 4,
            &audio_send_task_handle, 0, AUDIO_SEND_MEMORY_CAPS) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio send task");
        vad_register_audio_callback(NULL, NULL);
        audio_play_release_resources();
        vQueueDeleteWithCaps(audio_send_free_slots);
        audio_send_free_slots = NULL;
        vQueueDeleteWithCaps(audio_send_queue);
        audio_send_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(audio_play_task, "audio_play", AUDIO_PLAY_TASK_STACK,
                                NULL, 3, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio playback task");
        vad_register_audio_callback(NULL, NULL);
        vTaskDeleteWithCaps(audio_send_task_handle);
        audio_send_task_handle = NULL;
        audio_play_release_resources();
        vQueueDeleteWithCaps(audio_send_free_slots);
        audio_send_free_slots = NULL;
        vQueueDeleteWithCaps(audio_send_queue);
        audio_send_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "VAD audio capture ready: pcm_s16le, 16000 Hz, mono");
    return ESP_OK;
}
