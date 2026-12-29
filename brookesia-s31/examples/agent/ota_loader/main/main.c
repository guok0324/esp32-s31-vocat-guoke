/**
 * VoCat ESP32-S31 Minimal Recovery OTA Loader (lives in `factory` 1.25 MiB legacy / 512 KiB expanded slot)
 *
 * Two-stage wireless OTA for 16 MB Flash with 10+ MB main app:
 *   1. Main Watch OS (`ota_0`) downloads & SHA-256 verifies `/sdcard/.ota/update.bin`,
 *      writes `/sdcard/.ota/pending.flag`, sets boot partition -> `factory` (this loader),
 *      and restarts.
 *   2. This minimal loader mounts MicroSD (CLK 24 / CMD 25 / D0 20), re-verifies SHA-256,
 *      writes `update.bin` cleanly into `ota_0`, keeps the flag until the app confirms, sets boot partition -> `ota_0`,
 *      and restarts into the new firmware while preserving NVS 100%.
 *   3. If power is lost mid-flash, the bootloader boots back into `factory` for a retry with the original card.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include "sdmmc_cmd.h"

static const char *TAG = "OtaLoader";

#define SD_PIN_CLK       GPIO_NUM_24
#define SD_PIN_CMD       GPIO_NUM_25
#define SD_PIN_D0        GPIO_NUM_20
#define LCD_BL_PIN       GPIO_NUM_46
#define PWR_LCD_PIN      GPIO_NUM_9   /* VoCat S31 peripheral/LCD 3.3V power (active LOW) */
#define PWR_AUDIO_PIN    GPIO_NUM_17  /* VoCat S31 codec power (active HIGH) */

#define OTA_BIN_PATH  "/sdcard/.ota/update.bin"
#define OTA_FLAG_PATH "/sdcard/.ota/pending.flag"
#define OTA_APPLIED_PATH "/sdcard/.ota/applied.flag"
#define CHUNK_SIZE    16384

static void set_backlight(int level)
{
    static bool bl_inited = false;
    if (!bl_inited) {
        gpio_config_t io = {
            .pin_bit_mask = 1ULL << LCD_BL_PIN,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
        bl_inited = true;
    }
    gpio_set_level(LCD_BL_PIN, level);
}

/* Clock out 120 dummy pulses with CMD high to release an SD card interrupted mid-read by a reset */
static void sd_bus_recover_clocks(void)
{
    gpio_reset_pin(SD_PIN_CLK);
    gpio_reset_pin(SD_PIN_CMD);
    gpio_reset_pin(SD_PIN_D0);

    gpio_config_t out_io = {
        .pin_bit_mask = (1ULL << SD_PIN_CLK) | (1ULL << SD_PIN_CMD),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out_io);
    gpio_config_t in_io = {
        .pin_bit_mask = (1ULL << SD_PIN_D0),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_io);

    gpio_set_level(SD_PIN_CMD, 1);
    for (int i = 0; i < 120; ++i) {
        gpio_set_level(SD_PIN_CLK, 1);
        esp_rom_delay_us(20);
        gpio_set_level(SD_PIN_CLK, 0);
        esp_rom_delay_us(20);
    }
    gpio_reset_pin(SD_PIN_CLK);
    gpio_reset_pin(SD_PIN_CMD);
    gpio_reset_pin(SD_PIN_D0);
    vTaskDelay(pdMS_TO_TICKS(50));
}

static void set_periph_power(bool on, bool also_audio)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PWR_LCD_PIN) | (1ULL << PWR_AUDIO_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(PWR_LCD_PIN, on ? 0 : 1);
    gpio_set_level(PWR_AUDIO_PIN, (on && also_audio) ? 1 : 0);
}

static bool mount_sd(sdmmc_card_t **out_card)
{
    for (int attempt = 1; attempt <= 4; ++attempt) {
        if (attempt == 2) {
            ESP_LOGW(TAG, "Recovering SD bus before mount retry 2/4...");
            sd_bus_recover_clocks();
        } else if (attempt == 3) {
            ESP_LOGW(TAG, "Cold power-cycling peripheral rail before mount retry 3/4...");
            set_periph_power(false, false);
            vTaskDelay(pdMS_TO_TICKS(350));
            set_periph_power(true, true);
            vTaskDelay(pdMS_TO_TICKS(250));
            sd_bus_recover_clocks();
        } else if (attempt == 4) {
            ESP_LOGW(TAG, "Retrying SD mount at probing speed 4/4...");
            sd_bus_recover_clocks();
        }
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        host.slot = SDMMC_HOST_SLOT_0;
        host.flags |= SDMMC_HOST_FLAG_1BIT;
        host.max_freq_khz = (attempt <= 2) ? SDMMC_FREQ_DEFAULT : SDMMC_FREQ_PROBING;

        sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
        slot.width = 1;
        slot.clk = SD_PIN_CLK;
        slot.cmd = SD_PIN_CMD;
        slot.d0 = SD_PIN_D0;
        slot.d1 = GPIO_NUM_NC;
        slot.d2 = GPIO_NUM_NC;
        slot.d3 = GPIO_NUM_NC;
        slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

        esp_vfs_fat_sdmmc_mount_config_t mcfg = {
            .format_if_mount_failed = false,
            .max_files = 4,
            .allocation_unit_size = 16 * 1024,
            .disk_status_check_enable = false,
            .use_one_fat = false,
        };

        esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mcfg, out_card);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "SD mounted on attempt %d", attempt);
            return true;
        }
        ESP_LOGW(TAG, "SD mount attempt %d failed: %s", attempt, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    return false;
}

/* IDF validates ota_0 before selecting it. Never consume the only retry marker
 * when the app may be partially written, or when verification was inconclusive. */
static void boot_main_app(const esp_partition_t *ota0, sdmmc_card_t *card, bool discard_invalid)
{
    const esp_err_t err = esp_ota_set_boot_partition(ota0);
    if (err == ESP_OK && card && discard_invalid && remove(OTA_FLAG_PATH) != 0) {
        ESP_LOGW(TAG, "Could not remove invalid pending flag");
    }
    if (card) esp_vfs_fat_sdcard_unmount("/sdcard", card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Recovery waiting: cannot select ota_0: %s", esp_err_to_name(err));
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static bool read_expected_sha256(char out_hex[65])
{
    out_hex[0] = '\0';
    FILE *f = fopen(OTA_FLAG_PATH, "rb");
    if (!f) return false;
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "sha256=", 7) == 0) {
            char *p = line + 7;
            size_t n = 0;
            while (n < 64 && isxdigit((unsigned char)p[n])) {
                out_hex[n] = (char)tolower((unsigned char)p[n]);
                n++;
            }
            if (n != 64 || (p[n] && p[n] != '\r' && p[n] != '\n')) n = 0;
            out_hex[n] = '\0';
            break;
        }
    }
    const bool read_ok = !ferror(f);
    return fclose(f) == 0 && read_ok;
}

typedef enum { STAGED_UNAVAILABLE, STAGED_INVALID, STAGED_VALID } staged_status_t;

static staged_status_t verify_file_sha256(const char *path, const char *expected_hex, size_t *out_size)
{
    if (!expected_hex || strlen(expected_hex) != 64) return STAGED_INVALID;
    FILE *f = fopen(path, "rb");
    if (!f) return STAGED_UNAVAILABLE;
    uint8_t *buf = (uint8_t *)malloc(CHUNK_SIZE);
    if (!buf) {
        fclose(f);
        return STAGED_UNAVAILABLE;
    }

    psa_hash_operation_t ctx = PSA_HASH_OPERATION_INIT;
    bool ok = psa_crypto_init() == PSA_SUCCESS && psa_hash_setup(&ctx, PSA_ALG_SHA_256) == PSA_SUCCESS;

    size_t total = 0;
    size_t n = 0;
    unsigned chunks = 0;
    while (ok && (n = fread(buf, 1, CHUNK_SIZE, f)) > 0) {
        ok = psa_hash_update(&ctx, buf, n) == PSA_SUCCESS;
        total += n;
        if ((++chunks & 7u) == 0) {
            vTaskDelay(1);
        }
    }
    ok = ok && feof(f) && !ferror(f);
    if (fclose(f) != 0) ok = false;
    free(buf);

    uint8_t dig[32] = {0};
    size_t dig_len = 0;
    ok = ok && psa_hash_finish(&ctx, dig, sizeof(dig), &dig_len) == PSA_SUCCESS && dig_len == sizeof(dig);
    psa_hash_abort(&ctx);
    if (!ok) return STAGED_UNAVAILABLE;

    if (out_size) *out_size = total;
    if (total < 65536) return STAGED_INVALID;

    char actual[65] = {0};
    for (int i = 0; i < 32; ++i) snprintf(actual + i * 2, 3, "%02x", dig[i]);
    ESP_LOGI(TAG, "Staged OTA file size=%u sha256=%s", (unsigned)total, actual);

    if (strcmp(actual, expected_hex) != 0) {
        ESP_LOGE(TAG, "SHA-256 mismatch! expected=%s", expected_hex);
        return STAGED_INVALID;
    }
    return STAGED_VALID;
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== VoCat S31 Recovery OTA Loader v1.0 ===");
    /* Enable VoCat S31 peripheral 3.3V power rail (GPIO9 active LOW) before SD init */
    set_periph_power(true, true);
    vTaskDelay(pdMS_TO_TICKS(150));

    const esp_partition_t *ota0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (!ota0) {
        ESP_LOGE(TAG, "ota_0 partition missing in partition table!");
        return;
    }

    sdmmc_card_t *card = NULL;
    if (!mount_sd(&card)) {
        ESP_LOGI(TAG, "No SD card; booting ota_0 directly.");
        boot_main_app(ota0, NULL, false);
        return;
    }

    char expected_sha[65] = {0};
    if (!read_expected_sha256(expected_sha)) {
        ESP_LOGI(TAG, "No readable pending OTA flag; attempting ota_0.");
        boot_main_app(ota0, card, false);
        return;
    }

    /* Keep backlight OFF during headless recovery flashing so uninitialized GRAM never shows snow */
    set_backlight(0);
    ESP_LOGI(TAG, "Pending OTA detected! Verifying %s ...", OTA_BIN_PATH);

    size_t bin_size = 0;
    const staged_status_t status = verify_file_sha256(OTA_BIN_PATH, expected_sha, &bin_size);
    if (status != STAGED_VALID || bin_size > ota0->size) {
        const bool invalid = status == STAGED_INVALID || bin_size > ota0->size;
        ESP_LOGE(TAG, "Staged firmware %s (%u B); checking ota_0 before fallback",
                 invalid ? "invalid" : "unavailable", (unsigned)bin_size);
        boot_main_app(ota0, card, invalid);
        return;
    }

    FILE *f = fopen(OTA_BIN_PATH, "rb");
    uint8_t *buf = (uint8_t *)malloc(CHUNK_SIZE);
    if (!f || !buf) {
        if (f) fclose(f);
        free(buf);
        boot_main_app(ota0, card, false);
        return;
    }

    esp_ota_handle_t ota_handle = 0;
    /* Use OTA_WITH_SEQUENTIAL_WRITES so sectors erase incrementally without tripping Task WDT */
    esp_err_t err = esp_ota_begin(ota0, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        fclose(f);
        free(buf);
        boot_main_app(ota0, card, false);
        return;
    }

    const TickType_t t_start = xTaskGetTickCount();
    size_t written = 0;
    int last_pct = -1;
    bool write_ok = true;
    size_t n = 0;
    unsigned chunks = 0;
    while ((n = fread(buf, 1, CHUNK_SIZE, f)) > 0) {
        err = esp_ota_write(ota_handle, buf, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed at %u: %s", (unsigned)written, esp_err_to_name(err));
            write_ok = false;
            break;
        }
        written += n;
        if ((++chunks & 3u) == 0) {
            vTaskDelay(1); /* Feed IDLE Task WDT every 64 KB */
        }
        int pct = (int)((written * 100ULL) / bin_size);
        if (pct >= last_pct + 5 || pct == 100) {
            last_pct = pct;
            ESP_LOGI(TAG, "Flashing ota_0: %d%% (%u / %u B)", pct, (unsigned)written, (unsigned)bin_size);
        }
    }

    if (ferror(f) || written != bin_size) write_ok = false;
    fclose(f);
    free(buf);
    ESP_LOGI(TAG, "Write loop finished (%u B in %u s)", (unsigned)written,
             (unsigned)((xTaskGetTickCount() - t_start) * portTICK_PERIOD_MS / 1000));

    if (write_ok) {
        err = esp_ota_end(ota_handle);
        if (err == ESP_OK) {
            err = esp_ota_set_boot_partition(ota0);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Recovery waiting: cannot select the updated app: %s", esp_err_to_name(err));
                esp_vfs_fat_sdcard_unmount("/sdcard", card);
                return;
            }
            // The updated application removes its package after it starts.
            FILE *applied = fopen(OTA_APPLIED_PATH, "wb");
            if (applied) {
                fputs(expected_sha, applied);
                fclose(applied);
            }
            esp_vfs_fat_sdcard_unmount("/sdcard", card);
            esp_restart();
            return;
        }
        ESP_LOGE(TAG, "esp_ota_end validation failed: %s", esp_err_to_name(err));
    } else {
        esp_ota_abort(ota_handle);
    }

    /* Keep the staged package for a manual retry after resolving the SD/flash error. */
    esp_vfs_fat_sdcard_unmount("/sdcard", card);
    ESP_LOGE(TAG, "Recovery waiting: restart after resolving the SD or flash error");
}
