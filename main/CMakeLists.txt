idf_component_register(SRCS 
                        "main.c"
                        "drivers/audio/audio.c"
                        "drivers/esp32c6_wifi/esp32c6_wifi.c"
                        "drivers/spiffs/spiffs.c"
                        "modules/vad/vad.c"
                        "modules/network/network.c"
                        "apps/app_web.c"
                        "apps/app_audio.c"
                        "apps/app_wav_play.c"
                        "apps/app_mainctrl.c"
                       INCLUDE_DIRS 
                        "."
                        "drivers/audio"
                        "drivers/spiffs"
                        "modules/vad"
                        "drivers/esp32c6_wifi"
                        "modules/network"
                        "apps"
                       PRIV_REQUIRES 
                        esp_psram
                        esp_driver_i2s 
                        esp_driver_gpio 
                        esp_driver_i2c
                        esp_http_server
                        spiffs
                       )

# Generate a SPIFFS image from ../spiffs and flash it with "idf.py flash".
spiffs_create_partition_image(storage ../spiffs FLASH_IN_PROJECT)
