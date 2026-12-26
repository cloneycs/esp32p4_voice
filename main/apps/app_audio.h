#ifndef _APP_AUDIO_H_
#define _APP_AUDIO_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "esp_err.h"

typedef enum {
    APP_AUDIO_PLAY_STATE_IDLE = 0,
    APP_AUDIO_PLAY_STATE_PLAYING,
    APP_AUDIO_PLAY_STATE_COMPLETED,
    APP_AUDIO_PLAY_STATE_ERROR,
} app_audio_play_state_t;

esp_err_t app_audio_init(void);
/*
 * Enables or pauses VAD upload. Queued PCM is sent asynchronously by the
 * audio send task; the caller never performs a blocking network write.
 */
void app_audio_set_vad_data_enabled(bool enabled);

/*
 * Starts PCM playback without waiting for playback to finish. The caller must
 * keep data valid until app_audio_get_play_state() no longer returns
 * APP_AUDIO_PLAY_STATE_PLAYING. COMPLETED means all PCM data was written to I2S.
 */
esp_err_t app_audio_play(const uint8_t *data, size_t len);

app_audio_play_state_t app_audio_get_play_state(void);
esp_err_t app_audio_get_play_error(void);

#endif
