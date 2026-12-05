/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <atomic>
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
#include <cstdlib>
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
#include "modules/display/screens/common.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/diag/i2c_probe.hpp"
#include "modules/power/battery.hpp"
#include "modules/storage/storage_manager.hpp"
#include "modules/media/music_session.hpp"
#include "modules/storage/sd_card.hpp"

#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
#include "driver/gpio.h"
#include "driver/touch_sens.h"
#include "esp_timer.h"
#include "brookesia/expression_emote/emote.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/storage/usb_transfer.hpp"

bool ai_agents_is_any_music_playing();

namespace {
touch_channel_handle_t s_shell_electrode = nullptr;
touch_sensor_handle_t s_shell_controller = nullptr;
std::atomic<int64_t> s_shell_reaction_started_us{0};
std::atomic<int64_t> s_shell_activity_us{0};
std::atomic_bool s_shell_sleeping{false};
enum class ShellCalibration { Idle, Requested, Collecting };
std::atomic<ShellCalibration> s_shell_calibration{ShellCalibration::Idle};
// These looping clips are stored at 20 FPS in anim_icon.
constexpr int64_t kLovingCycleUs = 43 * 50000LL;
constexpr int64_t kShockedCycleUs = 35 * 50000LL;
constexpr int64_t kConfusedCycleUs = 78 * 50000LL;
constexpr int64_t kShellPollUs = 10000;
constexpr int64_t kDoubleTapUs = 400000;
constexpr int64_t kPettingHoldUs = 500000;
constexpr int64_t kShellStuckHoldUs = 7 * kLovingCycleUs;
constexpr int64_t kEmoteIdleUs = 60000000;

constexpr int64_t shell_reaction_end(int64_t started, int64_t released)
{
    return started + (std::max<int64_t>(0, released - started - 1) / kLovingCycleUs + 1) * kLovingCycleUs;
}

static_assert(shell_reaction_end(100, 100) == 100 + kLovingCycleUs);
static_assert(shell_reaction_end(100, 101 + kLovingCycleUs) == 100 + 2 * kLovingCycleUs);

bool shell_on_emote()
{
    auto &display = Display::get_instance();
    return !display.booting() && display.current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) &&
           !watch_intercom::busy() && !watch_intercom::overlay_visible() &&
           !WifiProvisioning::get_instance().setup_open();
}

bool can_show_shell_reaction()
{
    return shell_on_emote() && !ai_agents_is_speaking();
}

void finish_shell_reaction()
{
    using Emote = esp_brookesia::service::helper::ExpressionEmote;
    int64_t started = s_shell_reaction_started_us.load();
    if (started <= 0 || !s_shell_reaction_started_us.compare_exchange_strong(started, -1)) return;
    if (!Display::get_instance().send_display_task([started] {
            if (!can_show_shell_reaction()) {
                s_shell_reaction_started_us.store(0);
                return;
            }
            if (!Emote::call_function_async(Emote::FunctionId::SetEmoji, "neutral",
                    [started](esp_brookesia::service::FunctionResult &&result) {
                        s_shell_reaction_started_us.store(result.success ? 0 : started);
                        if (result.success && ai_agents_is_any_music_playing()) ai_agents_refresh_bt_emote_banner();
                    })) {
                s_shell_reaction_started_us.store(started);
            }
        })) s_shell_reaction_started_us.store(started);
}

void play_shell_reaction(const char *face)
{
    using Emote = esp_brookesia::service::helper::ExpressionEmote;
    int64_t idle = 0;
    if (!s_shell_reaction_started_us.compare_exchange_strong(idle, -1)) return;
    if (!Display::get_instance().send_display_task([face] {
            if (can_show_shell_reaction()) esp_brookesia::expression::Emote::get_instance().set_music_active(false);
            if (!can_show_shell_reaction() || !Emote::is_running() ||
                !Emote::call_function_async(Emote::FunctionId::SetEmoji, face,
                [face](esp_brookesia::service::FunctionResult &&result) {
                    s_shell_reaction_started_us.store(result.success ? esp_timer_get_time() : 0);
                    if (result.success) {
                        s_shell_sleeping.store(false);
                        ESP_LOGI("VoCatIO", "Shell expression: %s", face);
                    }
                })) s_shell_reaction_started_us.store(0);
        })) s_shell_reaction_started_us.store(0);
}

void update_shell_idle(int64_t now)
{
    static int64_t next_check = 0;
    if (now < next_check) return;
    next_check = now + 500000;
    const auto activity = s_shell_activity_us.load();
    const bool should_sleep = now - activity >= kEmoteIdleUs;
    if (!should_sleep && !s_shell_sleeping.load()) return;
    using Emote = esp_brookesia::service::helper::ExpressionEmote;
    if (ai_agents_conversation_active() || ai_agents_is_any_music_playing() ||
            !can_show_shell_reaction() || !Emote::is_running()) return;
    Display::get_instance().send_display_task([activity, should_sleep] {
        if (s_shell_activity_us.load() != activity || s_shell_reaction_started_us.load() ||
            ai_agents_conversation_active() || ai_agents_is_any_music_playing() || !can_show_shell_reaction()) return;
        using NativeEmote = esp_brookesia::expression::Emote;
        const bool sleep_visible = NativeEmote::get_instance().boot_face() == NativeEmote::BootFace::Sleepy;
        if (sleep_visible == should_sleep) {
            s_shell_sleeping.store(should_sleep);
        } else if (Emote::call_function_async(Emote::FunctionId::SetEmoji, should_sleep ? "sleepy" : "neutral")) {
            s_shell_sleeping.store(should_sleep);
            ESP_LOGI("VoCatIO", "Shell idle face: %s", should_sleep ? "sleepy" : "neutral");
        } else {
            s_shell_sleeping.store(!should_sleep);
        }
    });
}

void poll_shell_touch(void *)
{
    static int64_t edge_us = 0;
    static bool touched = false;
    static bool petting = false;
    static bool began_speaking = false;
    static int64_t pressed_us = 0;
    static int64_t contact_us = 0;
    static int64_t first_tap_us = 0;
    static int64_t released_us = 0;
    static int64_t reaction_cycle_us = kLovingCycleUs;
    static int64_t release_threshold = 0;
    static int64_t idle_q8 = 0;
    static int64_t noise_q8 = 0;
    static int64_t previous_sample_q8 = 0;
    static unsigned settling = 0;
    static unsigned invalid_samples = 0;
    static bool waiting_for_release = false;
    const auto now = esp_timer_get_time();
    auto requested = ShellCalibration::Requested;
    if (s_shell_calibration.compare_exchange_strong(requested, ShellCalibration::Collecting)) {
        settling = invalid_samples = 0;
        waiting_for_release = touched = petting = false;
        pressed_us = first_tap_us = edge_us = 0;
        finish_shell_reaction();
        ESP_LOGI("VoCatIO", "Shell touch manual calibration requested");
    }
    uint32_t smooth[TOUCH_SAMPLE_CFG_NUM]{};
    constexpr unsigned settling_samples = 600000 / kShellPollUs;
    if (touch_channel_read_data(s_shell_electrode, TOUCH_CHAN_DATA_TYPE_SMOOTH, smooth) != ESP_OK ||
            smooth[0] == 0 || smooth[0] == UINT16_MAX) {
        settling = 0;
        edge_us = pressed_us = first_tap_us = 0;
        if (petting) released_us = now;
        touched = petting = false;
        if (invalid_samples == 0) finish_shell_reaction();
        if (++invalid_samples == settling_samples) {
            auto err = touch_sensor_stop_continuous_scanning(s_shell_controller);
            if (err == ESP_OK) err = touch_sensor_disable(s_shell_controller);
            if (err == ESP_OK) err = touch_sensor_enable(s_shell_controller);
            if (err == ESP_OK) err = touch_sensor_start_continuous_scanning(s_shell_controller);
            ESP_LOGW("VoCatIO", "Touch scan recovery: %s", esp_err_to_name(err));
        }
        finish_shell_reaction();
        update_shell_idle(now);
        return;
    }
    invalid_samples = 0;

    const auto sample_q8 = int64_t(smooth[0]) * 256;
    const auto sample_change = std::abs(sample_q8 - previous_sample_q8);
    previous_sample_q8 = sample_q8;
    if (waiting_for_release) {
        if (sample_q8 - idle_q8 < release_threshold) {
            waiting_for_release = false;
            settling = 0;
            ESP_LOGI("VoCatIO", "Shell touch released after recovery: sample=%lu", (unsigned long)smooth[0]);
        }
        finish_shell_reaction();
        update_shell_idle(now);
        return;
    }
    if (settling < settling_samples) {
        if (!settling || sample_change > sample_q8 / 32) {
            idle_q8 = sample_q8;
            noise_q8 = 0;
            settling = 0;
        }
        const auto drift = sample_q8 - idle_q8;
        idle_q8 += drift / 4;
        noise_q8 += (std::abs(drift) - noise_q8) / 4;
        if (++settling == settling_samples) {
            auto collecting = ShellCalibration::Collecting;
            s_shell_calibration.compare_exchange_strong(collecting, ShellCalibration::Idle);
            ESP_LOGI("VoCatIO", "Shell touch calibrated: idle=%lld noise=%lld", idle_q8 / 256, noise_q8 / 256);
        }
        return;
    }
    // The VoCat pad measured roughly 400 counts of startup drift and over 1200 on touch.
    const auto delta = sample_q8 - idle_q8;
    const auto press = std::max(idle_q8 / 32, 6 * noise_q8);
    if (!touched && delta < -press) {
        settling = 0;
        edge_us = pressed_us = first_tap_us = 0;
        finish_shell_reaction();
        ESP_LOGI("VoCatIO", "Shell touch recalibrating: sample=%lu idle=%lld", (unsigned long)smooth[0], idle_q8 / 256);
        return;
    }
    if (touched && now - contact_us >= kShellStuckHoldUs) {
        waiting_for_release = true;
        touched = petting = false;
        pressed_us = first_tap_us = edge_us = 0;
        ESP_LOGW("VoCatIO", "Shell touch held too long: sample=%lu idle=%lld release=%lld",
                 (unsigned long)smooth[0], idle_q8 / 256, release_threshold / 256);
        finish_shell_reaction();
        return;
    }
    const bool active = delta >= (touched ? release_threshold : press);
    if (!touched && !edge_us && !first_tap_us && !active) {
        const auto idle_delta = std::max(delta, -press / 2);
        idle_q8 += idle_delta / 320;
        noise_q8 += (std::min(sample_change, press / 2) - noise_q8) / 320;
    }
    if (active == touched) {
        edge_us = 0;
    } else if (!edge_us) {
        edge_us = now;
    } else {
        touched = active;
        ESP_LOGI("VoCatIO", "Shell touch %s: sample=%lu idle=%lld press=%lld release=%lld",
                 touched ? "down" : "up", (unsigned long)smooth[0], idle_q8 / 256, press / 256, release_threshold / 256);
        if (touched) {
            contact_us = edge_us;
            release_threshold = press / 2;
            began_speaking = ai_agents_is_speaking();
            pressed_us = shell_on_emote() && (began_speaking ||
                         (!s_shell_reaction_started_us.load() && can_show_shell_reaction())) ? edge_us : 0;
            if (pressed_us) s_shell_activity_us.store(now);
        } else if (petting) {
            petting = false;
            released_us = now;
            s_shell_activity_us.store(now);
        } else if (pressed_us) {
            const bool long_press = edge_us - pressed_us >= kPettingHoldUs;
            if (long_press && shell_on_emote() && ai_agents_is_speaking()) {
                first_tap_us = 0;
                ai_agents_interrupt_speaking();
            } else if (began_speaking || !can_show_shell_reaction()) {
                first_tap_us = 0;
            } else if (long_press) {
                first_tap_us = 0;
                released_us = edge_us;
                reaction_cycle_us = kLovingCycleUs;
                play_shell_reaction("loving");
            } else if (first_tap_us && pressed_us - first_tap_us <= kDoubleTapUs) {
                first_tap_us = 0;
                reaction_cycle_us = kConfusedCycleUs;
                play_shell_reaction("confused");
            } else first_tap_us = edge_us;
            pressed_us = 0;
        }
        edge_us = 0;
    }
    if (active && touched && pressed_us && now - pressed_us >= kPettingHoldUs) {
        pressed_us = first_tap_us = 0;
        if (shell_on_emote() && ai_agents_is_speaking()) {
            ai_agents_interrupt_speaking();
        } else if (!began_speaking && can_show_shell_reaction()) {
            petting = true;
            released_us = 0;
            reaction_cycle_us = kLovingCycleUs;
            play_shell_reaction("loving");
        }
    }
    // An in-flight press edge must finish debouncing before a single tap is emitted.
    if (!active && !touched && first_tap_us && now - first_tap_us >= kDoubleTapUs) {
        first_tap_us = 0;
        reaction_cycle_us = kShockedCycleUs;
        play_shell_reaction("shocked");
    }
    const auto started = s_shell_reaction_started_us.load();
    if (started > 0 && !petting &&
        now >= (reaction_cycle_us == kLovingCycleUs ? shell_reaction_end(started, released_us) : started + reaction_cycle_us)) {
        s_shell_activity_us.store(now);
        finish_shell_reaction();
    }
    if (!touched && !first_tap_us && !s_shell_reaction_started_us.load()) update_shell_idle(now);
}

esp_err_t start_shell_touch()
{
    // PAD1 and PAD2 may be wired to the same copper foil. Keep PAD2 high impedance.
    gpio_config_t unused{};
    unused.pin_bit_mask = 1ULL << GPIO_NUM_7;
    unused.mode = GPIO_MODE_DISABLE;
    auto err = gpio_config(&unused);
    if (err != ESP_OK) return err;

    touch_sensor_sample_config_t sample[] = {TOUCH_SENSOR_V3_DEFAULT_SAMPLE_CONFIG2(3, 29, 8, 3)};
    const touch_sensor_config_t config = TOUCH_SENSOR_DEFAULT_BASIC_CONFIG(1, sample);
    touch_sensor_handle_t controller = nullptr;
    err = touch_sensor_new_controller(&config, &controller);
    if (err != ESP_OK) return err;
    touch_channel_config_t channel{};
    channel.active_thresh[0] = 1000;
    const touch_sensor_filter_config_t filter = TOUCH_SENSOR_DEFAULT_FILTER_CONFIG();
    esp_timer_create_args_t timer_args{};
    timer_args.callback = poll_shell_touch;
    timer_args.name = "shell_touch";
    timer_args.skip_unhandled_events = true;
    esp_timer_handle_t timer = nullptr;
    if ((err = touch_sensor_new_channel(controller, 0, &channel, &s_shell_electrode)) == ESP_OK &&
        (err = touch_sensor_config_filter(controller, &filter)) == ESP_OK &&
        (err = touch_sensor_enable(controller)) == ESP_OK) {
        if ((err = touch_sensor_start_continuous_scanning(controller)) == ESP_OK) {
            s_shell_controller = controller;
            if ((err = esp_timer_create(&timer_args, &timer)) == ESP_OK &&
                (err = esp_timer_start_periodic(timer, kShellPollUs)) == ESP_OK) {
                s_shell_activity_us.store(esp_timer_get_time());
                return ESP_OK;
            }
            touch_sensor_stop_continuous_scanning(controller);
        }
        touch_sensor_disable(controller);
    }
    if (timer) esp_timer_delete(timer);
    if (s_shell_electrode) touch_sensor_del_channel(s_shell_electrode);
    touch_sensor_del_controller(controller);
    s_shell_electrode = nullptr;
    s_shell_controller = nullptr;
    return err;
}
} // namespace

bool vocat_shell_reaction_active()
{
    return s_shell_reaction_started_us.load() != 0;
}

void vocat_shell_request_calibration()
{
    s_shell_calibration.store(ShellCalibration::Requested);
}

bool vocat_shell_calibrating()
{
    return s_shell_calibration.load() != ShellCalibration::Idle;
}

void vocat_shell_screen_activity()
{
    s_shell_activity_us.store(esp_timer_get_time());
}
#endif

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
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    // Hold BL low before the LCD and PWM drivers take ownership of GPIO46.
    gpio_set_level(GPIO_NUM_46, 0);
    gpio_set_direction(GPIO_NUM_46, GPIO_MODE_OUTPUT);
#endif
    reset_residual_dma_peripherals_if_soft_boot();
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    gpio_set_level(GPIO_NUM_11, 1);
    const auto led_result = gpio_set_direction(GPIO_NUM_11, GPIO_MODE_INPUT_OUTPUT);
    ESP_LOGI("VoCatIO", "Mic LED GPIO11 inactive: %s",
             led_result == ESP_OK && gpio_get_level(GPIO_NUM_11) == 1 ? "high" : "unconfirmed");
#endif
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
        watch_alarm::AlarmManager::get_instance().prepare_sound();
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
        backend_scheduler->post_periodic([] {
            static std::atomic_bool queued{false};
            if (!queued.exchange(true) && !Display::get_instance().send_storage_task([] {
                static uint32_t reported_generation = 0;
                storage::poll_card();
                const auto generation = storage::sd_generation();
                if (reported_generation != generation && Display::get_instance().refresh_storage_screens()) {
                    reported_generation = generation;
                    auto &music = media::MusicSession::get_instance();
                    const auto playback = music.snapshot(false);
                    if (!storage::sd_ready() && playback.play_url.starts_with("file://sdcard/") &&
                        playback.state != media::PlayStatus::Idle) music.control("stop");
                    music.scan_local_tracks();
                }
                queued.store(false);
            })) queued.store(false);
            return true;
        }, 2000);
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        usb_transfer::start_detection();
        if (factory_ready) {
            const auto touch_result = start_shell_touch();
            ESP_LOGI("VoCatIO", "Shell PAD1/GPIO6: %s", esp_err_to_name(touch_result));
        }
#endif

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
