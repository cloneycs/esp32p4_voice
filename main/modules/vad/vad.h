#ifndef _VAD_H
#define _VAD_H

#include <stddef.h>
#include <stdint.h>

#include <esp_log.h>
#include <esp_err.h>

typedef void (*vad_audio_callback_t)(const uint8_t *data, size_t len, void *user_ctx);

esp_err_t vad_init(void);
esp_err_t vad_register_audio_callback(vad_audio_callback_t callback, void *user_ctx);
void vad_set_hold(int hold);

#endif
