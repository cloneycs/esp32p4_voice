#ifndef _APP_WAV_PLAY_H_
#define _APP_WAV_PLAY_H_

#include "esp_err.h"

typedef enum {
    APP_WAV_PLAY_STATE_IDLE = 0,
    APP_WAV_PLAY_STATE_PLAYING,
    APP_WAV_PLAY_STATE_COMPLETED,
    APP_WAV_PLAY_STATE_ERROR,
} app_wav_play_state_t;

// Starts playback without waiting for the audio to finish.
esp_err_t app_wav_play_start(const char *path);

// Must be polled until the state is COMPLETED or ERROR.
app_wav_play_state_t app_wav_play_get_state(void);
esp_err_t app_wav_play_get_error(void);

#endif
