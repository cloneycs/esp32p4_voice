#ifndef _AUDIO_H_
#define _AUDIO_H_

#include <esp_log.h>
#include <esp_err.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

esp_err_t audio_write(const uint8_t *data, size_t size, size_t *bytes_written, TickType_t ticks_to_wait);
esp_err_t audio_read(uint8_t *data, size_t size, size_t *bytes_read, TickType_t ticks_to_wait);
esp_err_t audio_init(void);

#endif
