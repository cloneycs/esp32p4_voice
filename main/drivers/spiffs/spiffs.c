#include "spiffs.h"

esp_err_t spiffs_init(void)
{
    if (esp_spiffs_mounted("storage")) {
        ESP_LOGI("spiffs", "SPIFFS already mounted at /spiffs");
        return ESP_OK;
    }

    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = "storage",
        .max_files = 5,
        .format_if_mount_failed = false
    };

    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK) {
        if (ret == ESP_ERR_INVALID_STATE && esp_spiffs_mounted("storage")) {
            ESP_LOGI("spiffs", "SPIFFS was already registered");
            return ESP_OK;
        }

        if (ret == ESP_FAIL) {
            ESP_LOGE("spiffs", "Failed to mount or format filesystem");
        } else if (ret == ESP_ERR_NOT_FOUND) {
            ESP_LOGE("spiffs", "Failed to find SPIFFS partition");
        } else {
            ESP_LOGE("spiffs", "Failed to initialize SPIFFS (%s)", esp_err_to_name(ret));
        }
        return ret;
    }

    size_t total = 0;
    size_t used = 0;
    ret = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret == ESP_OK) {
        ESP_LOGI("app_file", "SPIFFS mounted: %u/%u bytes used",
                 (unsigned int)used, (unsigned int)total);
    }
    return ret;
}