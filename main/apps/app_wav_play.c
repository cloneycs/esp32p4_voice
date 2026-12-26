#include "app_wav_play.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#define APP_WAV_READ_CHUNK 4096
#define APP_WAV_SAMPLE_RATE 16000

typedef struct {
    uint32_t data_offset;
    uint32_t data_size;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint32_t sample_rate;
} wav_info_t;

static const char *TAG = "app_wav_play";
static FILE *wav_file = NULL;
EXT_RAM_BSS_ATTR static uint8_t wav_read_buffer[1024 * 512];
static const uint8_t *wav_pcm_data = NULL;
static bool wav_pcm_data_is_heap = false;
static app_wav_play_state_t wav_play_state = APP_WAV_PLAY_STATE_IDLE;
static esp_err_t wav_play_last_error = ESP_OK;

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] |
           ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static bool read_file_at(FILE *file, size_t offset, void *data, size_t len)
{
    if (file == NULL || fseek(file, (long)offset, SEEK_SET) != 0) {
        return false;
    }
    return fread(data, 1, len, file) == len;
}

static bool parse_pcm_wav(FILE *file, wav_info_t *info)
{
    uint8_t riff[12];
    if (!read_file_at(file, 0, riff, sizeof(riff)) ||
        memcmp(riff, "RIFF", 4) != 0 ||
        memcmp(riff + 8, "WAVE", 4) != 0) {
        ESP_LOGE(TAG, "Invalid WAV RIFF header");
        return false;
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        return false;
    }
    long file_size = ftell(file);
    if (file_size < 0) {
        return false;
    }

    bool found_fmt = false;
    size_t offset = sizeof(riff);
    while (offset + 8 <= (size_t)file_size) {
        uint8_t chunk_header[8];
        if (!read_file_at(file, offset, chunk_header, sizeof(chunk_header))) {
            return false;
        }

        uint32_t chunk_size = read_le32(chunk_header + 4);
        size_t chunk_data_offset = offset + sizeof(chunk_header);
        size_t chunk_end = chunk_data_offset + chunk_size;
        if (chunk_end > (size_t)file_size) {
            ESP_LOGE(TAG, "Invalid WAV chunk size");
            return false;
        }

        if (memcmp(chunk_header, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (chunk_size < sizeof(fmt) ||
                !read_file_at(file, chunk_data_offset, fmt, sizeof(fmt))) {
                ESP_LOGE(TAG, "Invalid WAV fmt chunk");
                return false;
            }

            uint16_t audio_format = read_le16(fmt);
            info->channels = read_le16(fmt + 2);
            info->sample_rate = read_le32(fmt + 4);
            info->bits_per_sample = read_le16(fmt + 14);
            found_fmt = true;

            if (audio_format != 1 || info->channels != 1 ||
                info->sample_rate != APP_WAV_SAMPLE_RATE ||
                info->bits_per_sample != 16) {
                ESP_LOGE(TAG,
                         "Unsupported WAV format: format=%u channels=%u rate=%lu bits=%u",
                         audio_format, info->channels,
                         (unsigned long)info->sample_rate,
                         info->bits_per_sample);
                return false;
            }
        } else if (memcmp(chunk_header, "data", 4) == 0) {
            if (!found_fmt) {
                ESP_LOGE(TAG, "WAV data chunk precedes fmt chunk");
                return false;
            }

            info->data_offset = (uint32_t)chunk_data_offset;
            info->data_size = chunk_size;
            if (info->data_size == 0) {
                ESP_LOGE(TAG, "WAV contains no PCM data");
                return false;
            }
            return true;
        }

        offset = chunk_end + (chunk_size & 1U);
    }

    ESP_LOGE(TAG, "WAV data chunk not found");
    return false;
}

static void release_wav_data(void)
{
    if (wav_file != NULL) {
        fclose(wav_file);
        wav_file = NULL;
    }
    if (wav_pcm_data_is_heap && wav_pcm_data != NULL) {
        heap_caps_free((void *)wav_pcm_data);
    }
    wav_pcm_data = NULL;
    wav_pcm_data_is_heap = false;
}

static esp_err_t set_error(esp_err_t error)
{
    release_wav_data();
    wav_play_last_error = error;
    wav_play_state = APP_WAV_PLAY_STATE_ERROR;
    return error;
}

esp_err_t app_wav_play_start(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (wav_play_state == APP_WAV_PLAY_STATE_PLAYING) {
        return ESP_ERR_INVALID_STATE;
    }

    release_wav_data();
    wav_play_last_error = ESP_OK;
    wav_info_t wav = {0};

    wav_file = fopen(path, "rb");
    if (wav_file == NULL) {
        ESP_LOGE(TAG, "Failed to open %s", path);
        return set_error(ESP_ERR_NOT_FOUND);
    }

    if (!parse_pcm_wav(wav_file, &wav)) {
        return set_error(ESP_ERR_INVALID_RESPONSE);
    }

    if (wav.data_size > sizeof(wav_read_buffer)) {
        wav_pcm_data = heap_caps_malloc(wav.data_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        wav_pcm_data_is_heap = wav_pcm_data != NULL;
    } else {
        wav_pcm_data = wav_read_buffer;
    }
    if (wav_pcm_data == NULL) {
        ESP_LOGE(TAG, "Not enough memory for WAV data");
        return set_error(ESP_ERR_NO_MEM);
    }

    if (fseek(wav_file, (long)wav.data_offset, SEEK_SET) != 0) {
        return set_error(ESP_FAIL);
    }

    size_t total_read = 0;
    while (total_read < wav.data_size) {
        size_t remaining = wav.data_size - total_read;
        size_t request = remaining > APP_WAV_READ_CHUNK ? APP_WAV_READ_CHUNK : remaining;
        size_t bytes_read = fread((uint8_t *)wav_pcm_data + total_read, 1,
                                  request, wav_file);
        if (bytes_read == 0) {
            break;
        }
        total_read += bytes_read;
    }
    if (total_read != wav.data_size) {
        ESP_LOGE(TAG, "Failed to read complete WAV data");
        return set_error(ESP_FAIL);
    }

    fclose(wav_file);
    wav_file = NULL;

    ESP_LOGI(TAG, "Playing WAV: %u bytes, %lu Hz, mono, 16-bit",
             (unsigned int)wav.data_size, (unsigned long)wav.sample_rate);
    esp_err_t ret = app_audio_play(wav_pcm_data, wav.data_size);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WAV playback: %s", esp_err_to_name(ret));
        return set_error(ret);
    }

    wav_play_state = APP_WAV_PLAY_STATE_PLAYING;
    return ESP_OK;
}

app_wav_play_state_t app_wav_play_get_state(void)
{
    if (wav_play_state != APP_WAV_PLAY_STATE_PLAYING) {
        return wav_play_state;
    }

    app_audio_play_state_t audio_state = app_audio_get_play_state();
    if (audio_state == APP_AUDIO_PLAY_STATE_PLAYING) {
        return APP_WAV_PLAY_STATE_PLAYING;
    }

    if (audio_state == APP_AUDIO_PLAY_STATE_COMPLETED) {
        release_wav_data();
        wav_play_state = APP_WAV_PLAY_STATE_COMPLETED;
        ESP_LOGI(TAG, "WAV playback completed");
        return wav_play_state;
    }

    wav_play_last_error = audio_state == APP_AUDIO_PLAY_STATE_ERROR
                              ? app_audio_get_play_error()
                              : ESP_ERR_INVALID_STATE;
    wav_play_state = APP_WAV_PLAY_STATE_ERROR;
    release_wav_data();
    return wav_play_state;
}

esp_err_t app_wav_play_get_error(void)
{
    return wav_play_last_error;
}
