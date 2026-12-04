/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cstdint>
#include <utility>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "soc/hp_sys_clkrst_struct.h"
#include "hal/gdma_ll.h"
#include "hal/axi_dma_ll.h"
#include "hal/dma2d_ll.h"
#include "private/utils.hpp"
#include "brookesia/lib_utils.hpp"
#include "brookesia/service_manager.hpp"
#include "brookesia/service_display/service_display.hpp"
#include "modules/wifi_provisioning.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
#include "esp_app_format.h"
#include "esp_ota_ops.h"
#include "modules/ai_agents.hpp"
#include "modules/general_services.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/weather/weather_service.hpp"
#include "modules/profiler.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/diag/i2c_probe.hpp"
#include "modules/power/battery.hpp"
#include "modules/storage/storage_manager.hpp"
#include "modules/storage/sd_card.hpp"

static void log_psram(const char *stage)
{
    ESP_LOGI("MEMCHK", "%s: psram free=%u largest=%u | sram free=%u largest=%u", stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

using namespace esp_brookesia;

static void reset_residual_dma_peripherals_if_soft_boot()
{
    esp_reset_reason_t reason = esp_reset_reason();
    if (reason == ESP_RST_POWERON || reason == ESP_RST_DEEPSLEEP) {
        return;
    }
    if (HP_SYS_CLKRST.axi_pdma_ctrl0.reg_axi_pdma_sys_clk_en) {
        for (int i = 0; i < GDMA_LL_AXI_PAIRS_PER_GROUP; ++i) {
            axi_dma_ll_tx_abort(AXI_DMA_LL_GET_HW(0), i, true);
            axi_dma_ll_rx_abort(AXI_DMA_LL_GET_HW(0), i, true);
            for (uint32_t t = 0; t < 100000 && !axi_dma_ll_tx_is_reset_avail(AXI_DMA_LL_GET_HW(0), i); ++t) {}
            for (uint32_t t = 0; t < 100000 && !axi_dma_ll_rx_is_reset_avail(AXI_DMA_LL_GET_HW(0), i); ++t) {}
        }
    }
    if (dma2d_ll_is_bus_clock_enabled(0)) {
        for (int i = 0; i < DMA2D_LL_GET(RX_CHANS_PER_INST); ++i) {
            dma2d_ll_rx_abort(DMA2D_LL_GET_HW(0), i, true);
            for (uint32_t t = 0; t < 100000 && !dma2d_ll_rx_is_reset_avail(DMA2D_LL_GET_HW(0), i); ++t) {}
        }
        for (int i = 0; i < DMA2D_LL_GET(TX_CHANS_PER_INST); ++i) {
            dma2d_ll_tx_abort(DMA2D_LL_GET_HW(0), i, true);
            for (uint32_t t = 0; t < 100000 && !dma2d_ll_tx_is_reset_avail(DMA2D_LL_GET_HW(0), i); ++t) {}
        }
    }
    HP_SYS_CLKRST.i2s0_ctrl0.reg_i2s0_apb_rst_en = 1;
    HP_SYS_CLKRST.i2s1_ctrl0.reg_i2s1_apb_rst_en = 1;
    HP_SYS_CLKRST.ahb_pdma_ctrl0.reg_ahb_pdma_rst_en = 1;
    HP_SYS_CLKRST.axi_pdma_ctrl0.reg_axi_pdma_rst_en = 1;
    HP_SYS_CLKRST.dma2d_ctrl0.reg_dma2d_rst_en = 1;
    HP_SYS_CLKRST.lcdcam_ctrl0.reg_lcdcam_apb_rst_en = 1;
    HP_SYS_CLKRST.lcdcam_ctrl0.reg_lcdcam_rst_en = 1;
    HP_SYS_CLKRST.i2s0_ctrl0.reg_i2s0_apb_rst_en = 0;
    HP_SYS_CLKRST.i2s1_ctrl0.reg_i2s1_apb_rst_en = 0;
    HP_SYS_CLKRST.ahb_pdma_ctrl0.reg_ahb_pdma_rst_en = 0;
    HP_SYS_CLKRST.axi_pdma_ctrl0.reg_axi_pdma_rst_en = 0;
    HP_SYS_CLKRST.dma2d_ctrl0.reg_dma2d_rst_en = 0;
    HP_SYS_CLKRST.lcdcam_ctrl0.reg_lcdcam_apb_rst_en = 0;
    HP_SYS_CLKRST.lcdcam_ctrl0.reg_lcdcam_rst_en = 0;
    ESP_LOGI("Main", "Reset residual DMA/I2S/LCDCAM after soft reset (reason=%d)", (int)reason);
}

// A blank board cannot execute the app. These checks cover a bootable board
// with a compatible partition table but missing factory or resource data.
static bool factory_components_present()
{
#if CONFIG_IDF_TARGET_ESP32S31
    const auto *factory = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    if (!factory) return false;
    esp_app_desc_t description{};
    if (esp_ota_get_partition_description(factory, &description) != ESP_OK ||
        std::string_view(description.project_name, strnlen(description.project_name, sizeof(description.project_name))) != "vocat_ota_loader") {
        return false;
    }
    esp_image_header_t header{};
    if (esp_partition_read(factory, 0, &header, sizeof(header)) != ESP_OK ||
        header.magic != ESP_IMAGE_HEADER_MAGIC || !header.segment_count ||
        header.segment_count > ESP_IMAGE_MAX_SEGMENTS) return false;
    for (const char *name : {"model", "littlefs_data"}) {
        const auto *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, name);
        std::array<uint8_t, 64> sample{};
        if (!partition || esp_partition_read(partition, 0, sample.data(), sample.size()) != ESP_OK ||
            std::all_of(sample.begin(), sample.end(), [](uint8_t value) { return value == 0xff; })) return false;
    }
#endif
    return true;
}

extern "C" void app_main(void)
{
    reset_residual_dma_peripherals_if_soft_boot();
#if CONFIG_EXAMPLE_VOCAT_BMI270_BOOT_DIAGNOSTICS
    diag::check_bmi270_before_board_init();
#endif
    BROOKESIA_LOGI("\n\n=== Agent Chatbot Example ===\n");

    // Set log level to warning for some components to reduce log output
    esp_log_level_set("ESP_GMF_TASK", ESP_LOG_WARN);
    esp_log_level_set("ESP_GMF_FILE", ESP_LOG_WARN);
    esp_log_level_set("ESP_GMF_PORT", ESP_LOG_WARN);
    esp_log_level_set("ESP_GMF_POOL", ESP_LOG_WARN);
    esp_log_level_set("ESP_ES_PARSER", ESP_LOG_WARN);
    esp_log_level_set("GMF_AFE", ESP_LOG_WARN);
    esp_log_level_set("ESP_GMF_AENC", ESP_LOG_WARN);
    esp_log_level_set("AFE_MANAGER", ESP_LOG_WARN);
    esp_log_level_set("AUD_RENDER", ESP_LOG_WARN);
    esp_log_level_set("AUDIO_PROCESSOR", ESP_LOG_WARN);
    esp_log_level_set("AUD_SIMP_PLAYER", ESP_LOG_WARN);
    esp_log_level_set("AUD_SDEC", ESP_LOG_WARN);
    esp_log_level_set("AFE_CONFIG", ESP_LOG_WARN);
    esp_log_level_set("NEW_DATA_BUS", ESP_LOG_WARN);
    esp_log_level_set("ESP_XIAOZHI_MQTT", ESP_LOG_WARN);
    esp_log_level_set("ESP_XIAOZHI_CHAT", ESP_LOG_WARN);
    esp_log_level_set("AFE", ESP_LOG_ERROR);

    // Flash reads disable the cache on this build. Check from the IDF main
    // task's internal-SRAM stack before starting the PSRAM backend workers.
    const bool factory_ready = factory_components_present();

    /* Create a task scheduler for backend usage */
    std::shared_ptr<lib_utils::TaskScheduler> backend_scheduler;
    BROOKESIA_CHECK_EXCEPTION_EXIT(
        backend_scheduler = std::make_shared<lib_utils::TaskScheduler>(), "Failed to create task scheduler"
    );
    auto start_result = backend_scheduler->start({
        .worker_configs = {
            {
                .name = "BackendWorker1",
                .core_id = 0,
                .priority = 6,
                .stack_size = 10 * 1024,
            },
            {
                .name = "BackendWorker2",
                .core_id = 1,
                .priority = 6,
                .stack_size = 10 * 1024,
            },
        }
    });
    BROOKESIA_CHECK_FALSE_EXIT(start_result, "Failed to start task scheduler");

    auto setup_task = [backend_scheduler, factory_ready]() {
        /* Initialize general services */
        service::Display::get_instance().set_start_with_backlight_off();
        BROOKESIA_CHECK_FALSE_EXIT(GeneralServices::get_instance().init(backend_scheduler), "Failed to start general services");
        if (!Display::get_instance().prepare_startup()) {
            ESP_LOGW("Main", "Early display unavailable; retrying when the UI starts");
        }
        GeneralServices::get_instance().init_audio();

        /* Load persistent runtime settings (music API, camera params, web stream toggle, UI theme). */
        watch_config::init();
        watch_ui::init_theme_id(watch_config::get().ui_theme);
        /* Initialize watch alarms & notification center store (NVS internal-SRAM safe). */
        watch_alarm::AlarmManager::get_instance().init();
        /* Initialize Caiyun Weather service (NVS city list + background refresh). */
        watch_weather::WeatherService::get_instance().init();

        log_psram("before device");
        GeneralServices::get_instance().start_device();
        /* Optional microSD card; media goes to the card when present. */
        storage::mount();
        log_psram("after device");
#if CONFIG_EXAMPLE_VOCAT_BMI270_BOOT_DIAGNOSTICS
        diag::check_bmi270_after_device_init();
#endif
#if CONFIG_EXAMPLE_I2C_ACK_DIAGNOSTICS
        diag::run_i2c_probe();
#endif
        /* 启动 BQ27xxx 电量计采集（复用板级共享 i2c_master 总线） */
        battery::init();

        /* Initialize AI agents */
        AI_Agents::get_instance().init({
            .task_scheduler = backend_scheduler,
        });
        AI_Agents::get_instance().init_coze();
        AI_Agents::get_instance().init_openai();
        AI_Agents::get_instance().init_xiaozhi();
        log_psram("after agents");

        /* Start display UI */
        Display::get_instance().start({
            .task_scheduler = backend_scheduler,
            .factory_components_present = factory_ready,
        });

        /* Start WiFi provisioning module */
        log_psram("after display");
        WifiProvisioning::get_instance().init({
            .task_scheduler = backend_scheduler,
        });
        WifiProvisioning::get_instance().start();
        log_psram("after wifi prov");
        GeneralServices::get_instance().start_bt_speaker();
        log_psram("after bt speaker");

        /* Start profiler */
        Profiler::get_instance().init({
            .task_scheduler = backend_scheduler,
            .thread_idle_cpu_usage_threshold = 1,
            .thread_stack_usage_threshold = 128,
            .mem_internal_largest_free_threshold = 10 * 1024,
            .mem_internal_free_percent_threshold = 10,
            .mem_external_largest_free_threshold = 500 * 1024,
            .mem_external_free_percent_threshold = 20,
        });
        Profiler::get_instance().start_thread_profiler(false);
        Profiler::get_instance().start_memory_profiler(false);
    };
    auto post_result = backend_scheduler->post(std::move(setup_task));
    BROOKESIA_CHECK_FALSE_EXIT(post_result, "Failed to post setup task");
}
