#include "modules/storage/sd_card.hpp"

#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

namespace storage {
namespace {
constexpr const char *TAG = "SdCard";
/* ESP-VoCat-S31-CoreBoard-V1_0 schematic: SD_CLK=GPIO24, SD_CMD=GPIO25, SD_DAT0=GPIO20 (1-bit) */
constexpr int PIN_CLK = 24;
constexpr int PIN_CMD = 25;
constexpr int PIN_D0 = 20;
sdmmc_card_t *s_card = nullptr;
}  // namespace

SdCard &SdCard::get_instance()
{
    static SdCard instance;
    return instance;
}

bool SdCard::mount()
{
    if (mounted_) {
        return true;
    }
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = static_cast<gpio_num_t>(PIN_CLK);
    slot.cmd = static_cast<gpio_num_t>(PIN_CMD);
    slot.d0 = static_cast<gpio_num_t>(PIN_D0);
    slot.d1 = GPIO_NUM_NC;
    slot.d2 = GPIO_NUM_NC;
    slot.d3 = GPIO_NUM_NC;
    slot.cd = GPIO_NUM_NC;
    slot.wp = GPIO_NUM_NC;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed = false;
    mount_config.max_files = 8;
    mount_config.allocation_unit_size = 16 * 1024;

    esp_err_t ret = esp_vfs_fat_sdmmc_mount(mount_point_, &host, &slot, &mount_config, &s_card);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SD not mounted (%s) - using internal littlefs only", esp_err_to_name(ret));
        s_card = nullptr;
        return false;
    }
    mounted_ = true;
    capacity_mb_ = (static_cast<uint64_t>(s_card->csd.capacity) * s_card->csd.sector_size) / (1024 * 1024);
    ESP_LOGI(TAG, "SD mounted at %s, %llu MB", mount_point_, static_cast<unsigned long long>(capacity_mb_));
    return true;
}

bool SdCard::unmount()
{
    if (!mounted_) {
        return true;
    }
    esp_vfs_fat_sdcard_unmount(mount_point_, s_card);
    s_card = nullptr;
    mounted_ = false;
    return true;
}
}  // namespace storage
