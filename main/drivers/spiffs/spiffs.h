#ifndef _APP_FILE_H_
#define _APP_FILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_spiffs.h"
#include "esp_err.h"
#include "esp_log.h"

esp_err_t spiffs_init(void);

#endif
