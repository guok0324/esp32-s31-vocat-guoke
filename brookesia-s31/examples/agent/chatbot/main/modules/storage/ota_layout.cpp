#include "ota_layout.hpp"
#include "esp_partition.h"

bool watch_ota::has_expanded_layout()
{
    const auto *app = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
    const auto *recovery = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    return app && app->address == 0x70000 && app->size == 0xBC0000 &&
           recovery && recovery->address == 0xC30000 && recovery->size == 0x80000;
}
