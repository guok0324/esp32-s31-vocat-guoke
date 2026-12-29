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
#include "esp_memory_utils.h"
#include "esp_system.h"
#include "soc/hp_sys_clkrst_struct.h"
#include "hal/gdma_ll.h"
#include "hal/axi_dma_ll.h"
#include "hal/dma2d_ll.h"
#include "private/utils.hpp"
#include "brookesia/lib_utils.hpp"
#include "brookesia/service_manager.hpp"
#include "brookesia/service_display/service_display.hpp"
#include "brookesia/hal_adaptor/audio/device.hpp"
#include "modules/wifi_provisioning.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <string_view>
#include "esp_app_format.h"
#include "esp_ota_ops.h"
#include "modules/ai_agents.hpp"
#include "modules/audio/wake_word_model.hpp"
#include "modules/general_services.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/cloud/monitor_history.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/memo/memo_manager.hpp"
#include "modules/weather/weather_service.hpp"
#include "modules/profiler.hpp"
#include "modules/display/display.hpp"
#include "modules/display/screens/common.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/diag/i2c_probe.hpp"
#include "modules/diag/netease_trace.hpp"
#include "modules/power/battery.hpp"
#include "modules/hardware/status_led.hpp"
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
int s_shell_active_chan = 0; // 0 = GPIO6 (PAD1), 1 = GPIO7 (PAD2) on shared copper foil
std::atomic<int64_t> s_shell_reaction_started_us{0};
std::atomic<int64_t> s_shell_activity_us{0};
std::atomic_bool s_shell_sleeping{false};
std::atomic_bool s_shell_neutral_pending{false};
enum class ShellCalibration { Idle, Requested, Collecting };
std::atomic<ShellCalibration> s_shell_calibration{ShellCalibration::Idle};
// These looping clips are stored at 20 FPS in anim_icon.
constexpr int64_t kLovingCycleUs = 43 * 50000LL;
constexpr int64_t kShockedCycleUs = 35 * 50000LL;
constexpr int64_t kHappyCycleUs = 40 * 50000LL;
constexpr int64_t kConfusedCycleUs = 78 * 50000LL;
constexpr int64_t kShellPollUs = 10000;
constexpr int64_t kDoubleTapUs = 260000;        // Snappier 260 ms single/double-tap disambiguation
constexpr int64_t kMusicDoubleTapUs = 450000;   // Generous 450 ms double-tap window to pause music & wake XiaoZhi
constexpr int64_t kPettingHoldUs = 320000;      // Natural 320 ms hold starts gentle petting
constexpr int64_t kPettingBridgeUs = 320000;    // Brief finger lift <320 ms while rubbing keeps petting continuous
constexpr int64_t kInterruptSpeakHoldUs = 450000;
constexpr int64_t kReactionInterruptUs = 400000;// Allow re-trigger/chaining after 400 ms instead of locking 3.9 s
// 2 full loving animation cycles (~4.3 s): hard ceiling so a single hold or 2 back-to-back triggers
// never start a 3rd loving loop; immediately reset baseline + raise adaptive threshold headroom.
constexpr int64_t kShellStuckHoldUs = 2 * kLovingCycleUs;
constexpr int64_t kConsecutiveLovingWindowUs = 15000000LL; // Rolling 15 s window for consecutive loving triggers
constexpr int64_t kPostRecalLovingBlockUs = 3000000LL;     // 3 s cooldown after 2x loving cap reset
constexpr int64_t kAdaptiveBoostStepQ8 = int64_t(160) * 256;
constexpr int64_t kAdaptiveBoostMaxQ8 = int64_t(480) * 256;
constexpr int64_t kAdaptiveBoostDecayUs = 15000000LL;
constexpr int64_t kAdaptiveBoostDecayStepQ8 = int64_t(16) * 256;
// Only count a loving expression which really started during this hold.
// A release on the exact boundary must not become the new baseline.
constexpr bool sustained_pet(int64_t now, int64_t down, int64_t started, bool held, int64_t delta, int64_t threshold)
{
    return held && down > 0 && started >= down && now - started >= kShellStuckHoldUs && delta >= threshold;
}
static_assert(!sustained_pet(100 + kShellStuckHoldUs, 100, 320100, true, 400, 200));
static_assert(sustained_pet(320100 + kShellStuckHoldUs, 100, 320100, true, 400, 200));
static_assert(!sustained_pet(320100 + kShellStuckHoldUs, 100, 320100, true, 100, 200));
static_assert(!sustained_pet(320100 + kShellStuckHoldUs, 330100, 320100, true, 400, 200));
static_assert(!sustained_pet(320100 + kShellStuckHoldUs - 1, 100, 320100, true, 400, 200));
static_assert(!sustained_pet(320100 + kShellStuckHoldUs, 100, 320100, false, 400, 200));
constexpr int64_t kEmoteIdleUs = 60000000;

void configure_inactive_foil_pin(int active_chan)
{
    // Both GPIO6 (CH0) and GPIO7 (CH1) are wired to the same copper foil.
    // Keep the non-scanning pin strictly floating high-Z (no pull-up/down) so it never bleeds charge.
    gpio_config_t unused{};
    unused.pin_bit_mask = 1ULL << (active_chan == 0 ? GPIO_NUM_7 : GPIO_NUM_6);
    unused.mode = GPIO_MODE_DISABLE;
    unused.pull_up_en = GPIO_PULLUP_DISABLE;
    unused.pull_down_en = GPIO_PULLDOWN_DISABLE;
    unused.intr_type = GPIO_INTR_DISABLE;
    (void)gpio_config(&unused);
}

esp_err_t switch_shell_touch_channel(int next_chan)
{
    if (!s_shell_controller) return ESP_ERR_INVALID_STATE;
    (void)touch_sensor_stop_continuous_scanning(s_shell_controller);
    (void)touch_sensor_disable(s_shell_controller);
    if (s_shell_electrode) {
        (void)touch_sensor_del_channel(s_shell_electrode);
        s_shell_electrode = nullptr;
    }
    configure_inactive_foil_pin(next_chan);
    touch_channel_config_t channel{};
    channel.active_thresh[0] = 800;
    esp_err_t err = touch_sensor_new_channel(s_shell_controller, next_chan, &channel, &s_shell_electrode);
    if (err == ESP_OK) err = touch_sensor_enable(s_shell_controller);
    if (err == ESP_OK) err = touch_sensor_start_continuous_scanning(s_shell_controller);
    if (err == ESP_OK) {
        s_shell_active_chan = next_chan;
        ESP_LOGW("VoCatIO", "Shell touch switched active foil pin to CH%d (GPIO%d)",
                 next_chan, next_chan == 0 ? 6 : 7);
    }
    return err;
}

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

bool can_shell_music_wake()
{
    if (!watch_config::get().shell_music_wake) return false;
    auto &display = Display::get_instance();
    if (display.booting() || watch_intercom::busy() || watch_intercom::overlay_visible() ||
        WifiProvisioning::get_instance().setup_open() || ai_agents_conversation_active()) {
        return false;
    }
    const std::string cur = display.current_screen_name();
    if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera)) return false;
    if (ai_agents_is_any_music_playing()) return true;
    return cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease) ||
           cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music);
}

void finish_shell_reaction()
{
    using Emote = esp_brookesia::service::helper::ExpressionEmote;
    int64_t started = s_shell_reaction_started_us.load();
    if (started <= 0 || !s_shell_reaction_started_us.compare_exchange_strong(started, -1)) return;
    if (!Display::get_instance().send_display_task([started] {
            if (!can_show_shell_reaction()) {
                // If user navigated away from Emote before the looping reaction ended (e.g. opened
                // Settings/ControlCenter), mark neutral restore pending so returning to Emote does
                // not leave "loving" looping forever.
                if (!ai_agents_is_speaking() && !ai_agents_conversation_active()) {
                    s_shell_neutral_pending.store(true);
                }
                s_shell_reaction_started_us.store(0);
                return;
            }
            if (!Emote::call_function_async(Emote::FunctionId::SetEmoji, "neutral",
                    [started](esp_brookesia::service::FunctionResult &&result) {
                        s_shell_reaction_started_us.store(result.success ? 0 : started);
                        if (result.success) {
                            s_shell_neutral_pending.store(false);
                            if (ai_agents_is_any_music_playing()) ai_agents_refresh_bt_emote_banner();
                        }
                    })) {
                s_shell_reaction_started_us.store(started);
            }
        })) s_shell_reaction_started_us.store(started);
}

void flush_pending_neutral_restore()
{
    if (!s_shell_neutral_pending.load()) return;
    if (ai_agents_is_speaking() || ai_agents_conversation_active()) {
        s_shell_neutral_pending.store(false);
        return;
    }
    if (!can_show_shell_reaction() || s_shell_reaction_started_us.load() != 0) return;
    if (!s_shell_neutral_pending.exchange(false)) return;
    using Emote = esp_brookesia::service::helper::ExpressionEmote;
    if (!Display::get_instance().send_display_task([] {
            if (ai_agents_is_speaking() || ai_agents_conversation_active() ||
                s_shell_reaction_started_us.load() != 0) {
                return;
            }
            if (!can_show_shell_reaction() || !Emote::is_running()) {
                s_shell_neutral_pending.store(true);
                return;
            }
            if (!Emote::call_function_async(Emote::FunctionId::SetEmoji, "neutral",
                    [](esp_brookesia::service::FunctionResult &&result) {
                        if (!result.success) {
                            s_shell_neutral_pending.store(true);
                        } else if (ai_agents_is_any_music_playing()) {
                            ai_agents_refresh_bt_emote_banner();
                        }
                    })) {
                s_shell_neutral_pending.store(true);
            }
        })) {
        s_shell_neutral_pending.store(true);
    }
}

void play_shell_reaction(const char *face, bool allow_interrupt = false)
{
    using Emote = esp_brookesia::service::helper::ExpressionEmote;
    int64_t prev = s_shell_reaction_started_us.load();
    if (prev < 0) return;
    if (prev > 0 && (!allow_interrupt || esp_timer_get_time() - prev < kReactionInterruptUs)) return;
    if (!s_shell_reaction_started_us.compare_exchange_strong(prev, -1)) return;
    if (!Display::get_instance().send_display_task([face, prev] {
            if (can_show_shell_reaction()) esp_brookesia::expression::Emote::get_instance().set_music_active(false);
            if (!can_show_shell_reaction() || !Emote::is_running() ||
                !Emote::call_function_async(Emote::FunctionId::SetEmoji, face,
                [face, prev](esp_brookesia::service::FunctionResult &&result) {
                    s_shell_reaction_started_us.store(result.success ? esp_timer_get_time() : prev);
                    if (result.success) {
                        s_shell_sleeping.store(false);
                        s_shell_neutral_pending.store(false);
                        ESP_LOGI("VoCatIO", "Shell expression: %s", face);
                    }
                })) s_shell_reaction_started_us.store(prev);
        })) s_shell_reaction_started_us.store(prev);
}

void update_shell_idle(int64_t now)
{
    static int64_t next_check = 0;
    if (now < next_check) return;
    next_check = now + 500000;
    const auto activity = s_shell_activity_us.load();
    const bool should_sleep = now - activity >= (watch_config::power_saver() ? kEmoteIdleUs / 4 : kEmoteIdleUs);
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
    static int64_t music_first_tap_us = 0;
    static bool music_wake_tap = false;
    static int64_t last_pet_lift_us = 0;
    static int64_t released_us = 0;
    static int64_t reaction_cycle_us = kLovingCycleUs;
    static int64_t release_threshold = 0;
    static int64_t idle_q8 = 0;
    static int64_t noise_q8 = 0;
    static int64_t previous_sample_q8 = 0;
    static unsigned settling = 0;
    static unsigned invalid_samples = 0;
    static unsigned recovery_attempts = 0;
    static uint32_t tap_variety = 0;
    static int64_t hold_level_q8 = 0;
    static int64_t rearmed_at = 0;
    static unsigned consecutive_loving = 0;
    static int64_t last_loving_us = 0;
    static int64_t loving_blocked_until_us = 0;
    static int64_t adaptive_press_boost_q8 = 0;
    static int64_t last_boost_decay_us = 0;
    const auto now = esp_timer_get_time();
    flush_pending_neutral_restore();
    auto reset_for_loving_cap = [&](const char *reason) {
        consecutive_loving = 0;
        last_loving_us = 0;
        loving_blocked_until_us = now + kPostRecalLovingBlockUs;
        adaptive_press_boost_q8 = std::min(adaptive_press_boost_q8 + kAdaptiveBoostStepQ8, kAdaptiveBoostMaxQ8);
        last_boost_decay_us = now;
        settling = 0;
        rearmed_at = 0;
        touched = petting = false;
        pressed_us = first_tap_us = music_first_tap_us = last_pet_lift_us = edge_us = contact_us = 0;
        music_wake_tap = false;
        released_us = now;
        s_shell_activity_us.store(now);
        finish_shell_reaction();
        ESP_LOGI("VoCatIO",
                 "Shell touch 2x loving cap (%s) -> resetting baseline & threshold (CH%d boost=+%lld)",
                 reason, s_shell_active_chan, adaptive_press_boost_q8 / 256);
    };
    auto requested = ShellCalibration::Requested;
    if (s_shell_calibration.compare_exchange_strong(requested, ShellCalibration::Collecting)) {
        settling = invalid_samples = recovery_attempts = 0;
        touched = petting = false;
        contact_us = hold_level_q8 = rearmed_at = 0;
        pressed_us = first_tap_us = music_first_tap_us = last_pet_lift_us = edge_us = 0;
        music_wake_tap = false;
        consecutive_loving = 0;
        last_loving_us = loving_blocked_until_us = 0;
        adaptive_press_boost_q8 = 0;
        finish_shell_reaction();
        ESP_LOGI("VoCatIO", "Shell touch manual calibration requested");
    }
    uint32_t smooth[TOUCH_SAMPLE_CFG_NUM]{};
    constexpr unsigned settling_samples = 300000 / kShellPollUs; // Fast 300 ms baseline settle
    if (!s_shell_electrode || touch_channel_read_data(s_shell_electrode, TOUCH_CHAN_DATA_TYPE_SMOOTH, smooth) != ESP_OK ||
            smooth[0] == 0 || smooth[0] == UINT16_MAX) {
        settling = 0;
        edge_us = pressed_us = first_tap_us = music_first_tap_us = last_pet_lift_us = 0;
        music_wake_tap = false;
        if (petting) released_us = now;
        touched = petting = false;
        contact_us = hold_level_q8 = rearmed_at = 0;
        if (invalid_samples == 0) finish_shell_reaction();
        if (++invalid_samples == settling_samples) {
            invalid_samples = 0;
            ++recovery_attempts;
            esp_err_t err = ESP_OK;
            if (recovery_attempts >= 2) {
                // Failover to the second pin wired to the same copper foil (GPIO6 <-> GPIO7).
                err = switch_shell_touch_channel(1 - s_shell_active_chan);
                recovery_attempts = 0;
            } else {
                err = touch_sensor_stop_continuous_scanning(s_shell_controller);
                if (err == ESP_OK) err = touch_sensor_disable(s_shell_controller);
                if (err == ESP_OK) err = touch_sensor_enable(s_shell_controller);
                if (err == ESP_OK) err = touch_sensor_start_continuous_scanning(s_shell_controller);
                ESP_LOGW("VoCatIO", "Touch scan recovery (CH%d): %s", s_shell_active_chan, esp_err_to_name(err));
            }
        }
        finish_shell_reaction();
        update_shell_idle(now);
        return;
    }
    invalid_samples = 0;
    recovery_attempts = 0;

    const auto sample_q8 = int64_t(smooth[0]) * 256;
    const auto sample_change = std::abs(sample_q8 - previous_sample_q8);
    previous_sample_q8 = sample_q8;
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
            ESP_LOGI("VoCatIO", "Shell touch calibrated (CH%d/GPIO%d): idle=%lld noise=%lld",
                     s_shell_active_chan, s_shell_active_chan == 0 ? 6 : 7, idle_q8 / 256, noise_q8 / 256);
        }
        return;
    }
    // Single copper foil shared by 2 pins has slightly higher stray capacitance; use an adaptive
    // threshold sensitive to gentle pats (~280-450 counts) while rejecting slow thermal/USB drift.
    const auto delta = sample_q8 - idle_q8;
    const auto raw_press = std::max(idle_q8 / 56, 7 * noise_q8);
    const auto base_press = std::clamp<int64_t>(raw_press, int64_t(220) * 256, int64_t(520) * 256);
    const auto press = std::clamp<int64_t>(base_press + adaptive_press_boost_q8,
                                           int64_t(220) * 256, int64_t(860) * 256);
    // After accepting a persistently high offset, a real finger lift can
    // uncover the old baseline. Relearn it promptly, even inside hysteresis.
    const auto drop = rearmed_at ? std::min(press, release_threshold) : press;
    if (!touched && delta < -drop) {
        rearmed_at = 0;
        settling = 0;
        consecutive_loving = 0;
        last_loving_us = loving_blocked_until_us = 0;
        adaptive_press_boost_q8 = 0;
        edge_us = pressed_us = first_tap_us = music_first_tap_us = last_pet_lift_us = 0;
        music_wake_tap = false;
        finish_shell_reaction();
        ESP_LOGI("VoCatIO", "Shell touch recalibrating: sample=%lu idle=%lld", (unsigned long)smooth[0], idle_q8 / 256);
        return;
    }
    const bool active = delta >= (touched ? release_threshold : press);
    if (petting && active) {
        // Smooth the last ~80ms so a single ADC spike cannot set the new idle.
        hold_level_q8 += (sample_q8 - hold_level_q8) / 8;
        const auto started = s_shell_reaction_started_us.load();
        const int64_t max_hold_us = (consecutive_loving >= 2) ? kLovingCycleUs : kShellStuckHoldUs;
        if (started > 0 && now - started >= max_hold_us) {
            const bool stuck_hold = sustained_pet(now, contact_us, started, touched, delta, release_threshold);
            reset_for_loving_cap(stuck_hold ? "2-cycle hold" : "2nd loving cap");
            return;
        }
    }
    if (rearmed_at) {
        if (now < rearmed_at) {
            idle_q8 += (sample_q8 - idle_q8) / 4;
            return;
        }
        rearmed_at = 0;
    }
    if (!touched && !edge_us && !first_tap_us && !music_first_tap_us && !active) {
        // Track gentle baseline drift faster in idle (1/160 per 10 ms) so warm hands/USB never cause drift lockout.
        const auto idle_delta = std::clamp(delta, -press / 2, press / 3);
        idle_q8 += idle_delta / 160;
        noise_q8 += (std::min(sample_change, press / 2) - noise_q8) / 200;
        if (consecutive_loving > 0 && last_loving_us > 0 && now - last_loving_us >= kConsecutiveLovingWindowUs) {
            consecutive_loving = 0;
            last_loving_us = 0;
        }
        if (adaptive_press_boost_q8 > 0 && now - last_boost_decay_us >= kAdaptiveBoostDecayUs) {
            adaptive_press_boost_q8 = std::max<int64_t>(0, adaptive_press_boost_q8 - kAdaptiveBoostDecayStepQ8);
            last_boost_decay_us = now;
        }
    }
    if (active == touched) {
        edge_us = 0;
    } else if (!edge_us) {
        edge_us = now;
    } else {
        touched = active;
        ESP_LOGI("VoCatIO", "Shell touch %s (CH%d): sample=%lu idle=%lld delta=%lld press=%lld",
                 touched ? "down" : "up", s_shell_active_chan, (unsigned long)smooth[0],
                 idle_q8 / 256, delta / 256, press / 256);
        if (touched) {
            if (Display::get_instance().is_screen_sleeping()) {
                Display::get_instance().wake_screen("shell_touch");
            } else {
                Display::get_instance().note_activity();
            }
            release_threshold = std::max(press * 45 / 100, 4 * noise_q8);
            began_speaking = ai_agents_is_speaking();
            const int64_t rstart = s_shell_reaction_started_us.load();
            const bool reaction_ready = (rstart == 0) || (rstart > 0 && now - rstart >= kReactionInterruptUs);
            // If user lifted finger briefly (<320 ms) during stroking/rubbing, resume petting seamlessly!
            contact_us = edge_us;
            if (last_pet_lift_us && edge_us - last_pet_lift_us <= kPettingBridgeUs &&
                    rstart > 0 && now - rstart < kShellStuckHoldUs && !began_speaking && can_show_shell_reaction()) {
                last_pet_lift_us = 0;
                first_tap_us = 0;
                pressed_us = 0;
                petting = true;
                hold_level_q8 = sample_q8;
                released_us = 0;
                s_shell_activity_us.store(now);
            } else {
                last_pet_lift_us = 0;
                const bool emote_ready = shell_on_emote() && (began_speaking || (reaction_ready && can_show_shell_reaction()));
                music_wake_tap = can_shell_music_wake();
                pressed_us = (emote_ready || music_wake_tap) ? edge_us : 0;
                if (pressed_us) s_shell_activity_us.store(now);
            }
        } else if (petting) {
            petting = false;
            music_wake_tap = false;
            last_pet_lift_us = now;
            released_us = now;
            s_shell_activity_us.store(now);
        } else if (pressed_us) {
            const int64_t held_us = edge_us - pressed_us;
            const bool allow_music_wake = music_wake_tap && can_shell_music_wake();
            music_wake_tap = false;
            if (held_us >= kInterruptSpeakHoldUs && shell_on_emote() && ai_agents_is_speaking()) {
                first_tap_us = music_first_tap_us = 0;
                ai_agents_interrupt_speaking();
            } else if (allow_music_wake && held_us < kPettingHoldUs) {
                first_tap_us = 0;
                if (music_first_tap_us && pressed_us - music_first_tap_us <= kMusicDoubleTapUs) {
                    music_first_tap_us = 0;
                    consecutive_loving = 0;
                    last_loving_us = 0;
                    Display::get_instance().post_backend_task([] {
                        (void)ai_agents_trigger_shell_music_wake();
                    });
                } else {
                    music_first_tap_us = edge_us;
                }
            } else if (began_speaking || !can_show_shell_reaction()) {
                first_tap_us = music_first_tap_us = 0;
            } else if (held_us >= kPettingHoldUs) {
                first_tap_us = music_first_tap_us = 0;
                if (now >= loving_blocked_until_us) {
                    if (last_loving_us > 0 && now - last_loving_us >= kConsecutiveLovingWindowUs) {
                        consecutive_loving = 0;
                    }
                    if (consecutive_loving >= 2) {
                        reset_for_loving_cap("3rd loving blocked");
                    } else {
                        ++consecutive_loving;
                        last_loving_us = now;
                        released_us = edge_us;
                        reaction_cycle_us = kLovingCycleUs;
                        play_shell_reaction("loving", true);
                    }
                }
            } else if (first_tap_us && pressed_us - first_tap_us <= kDoubleTapUs) {
                first_tap_us = music_first_tap_us = 0;
                consecutive_loving = 0;
                last_loving_us = 0;
                const bool alt = (tap_variety++ & 1U) != 0;
                reaction_cycle_us = alt ? kHappyCycleUs : kConfusedCycleUs;
                play_shell_reaction(alt ? "happy" : "confused", true);
            } else {
                music_first_tap_us = 0;
                first_tap_us = edge_us;
            }
            pressed_us = 0;
        }
        edge_us = 0;
    }
    if (active && touched && pressed_us) {
        const int64_t held_us = now - pressed_us;
        if (shell_on_emote() && ai_agents_is_speaking()) {
            if (held_us >= kInterruptSpeakHoldUs) {
                pressed_us = first_tap_us = music_first_tap_us = 0;
                music_wake_tap = false;
                ai_agents_interrupt_speaking();
            }
        } else if (!began_speaking && held_us >= kPettingHoldUs && can_show_shell_reaction()) {
            pressed_us = first_tap_us = music_first_tap_us = 0;
            music_wake_tap = false;
            if (now >= loving_blocked_until_us) {
                if (last_loving_us > 0 && now - last_loving_us >= kConsecutiveLovingWindowUs) {
                    consecutive_loving = 0;
                }
                if (consecutive_loving >= 2) {
                    reset_for_loving_cap("3rd loving blocked");
                } else {
                    ++consecutive_loving;
                    last_loving_us = now;
                    petting = true;
                    hold_level_q8 = sample_q8;
                    released_us = 0;
                    reaction_cycle_us = kLovingCycleUs;
                    play_shell_reaction("loving", true);
                }
            }
        }
    }
    if (!active && !touched && music_first_tap_us && now - music_first_tap_us >= kMusicDoubleTapUs) {
        music_first_tap_us = 0;
        if (shell_on_emote() && can_show_shell_reaction()) {
            consecutive_loving = 0;
            last_loving_us = 0;
            static constexpr const char *kTapFaces[3] = {"happy", "shocked", "winking"};
            const uint32_t idx = tap_variety++ % 3U;
            reaction_cycle_us = (idx == 0) ? kHappyCycleUs : kShockedCycleUs;
            play_shell_reaction(kTapFaces[idx], true);
        }
    }
    if (!active && !touched && first_tap_us && now - first_tap_us >= kDoubleTapUs) {
        first_tap_us = 0;
        consecutive_loving = 0;
        last_loving_us = 0;
        static constexpr const char *kTapFaces[3] = {"happy", "shocked", "winking"};
        const uint32_t idx = tap_variety++ % 3U;
        reaction_cycle_us = (idx == 0) ? kHappyCycleUs : kShockedCycleUs;
        play_shell_reaction(kTapFaces[idx], true);
    }
    const auto started = s_shell_reaction_started_us.load();
    if (started > 0 && !petting &&
        now >= (reaction_cycle_us == kLovingCycleUs ? shell_reaction_end(started, released_us) : started + reaction_cycle_us)) {
        s_shell_activity_us.store(now);
        if (reaction_cycle_us == kLovingCycleUs && consecutive_loving >= 2) {
            reset_for_loving_cap("2 consecutive loving");
        } else {
            finish_shell_reaction();
        }
    }
    if (!touched && !first_tap_us && !s_shell_reaction_started_us.load()) update_shell_idle(now);
}

esp_err_t start_shell_touch()
{
    // GPIO6 (CH0) and GPIO7 (CH1) are wired to the same copper foil.
    // Start scanning on CH0 (GPIO6) with GPIO7 strictly high-Z; failover to CH1 automatically if saturated.
    s_shell_active_chan = 0;
    configure_inactive_foil_pin(s_shell_active_chan);

    touch_sensor_sample_config_t sample[] = {TOUCH_SENSOR_V3_DEFAULT_SAMPLE_CONFIG2(3, 29, 8, 3)};
    const touch_sensor_config_t config = TOUCH_SENSOR_DEFAULT_BASIC_CONFIG(1, sample);
    touch_sensor_handle_t controller = nullptr;
    auto err = touch_sensor_new_controller(&config, &controller);
    if (err != ESP_OK) return err;
    touch_channel_config_t channel{};
    channel.active_thresh[0] = 800;
    const touch_sensor_filter_config_t filter = TOUCH_SENSOR_DEFAULT_FILTER_CONFIG();
    esp_timer_create_args_t timer_args{};
    timer_args.callback = poll_shell_touch;
    timer_args.name = "shell_touch";
    timer_args.skip_unhandled_events = true;
    esp_timer_handle_t timer = nullptr;
    if ((err = touch_sensor_new_channel(controller, s_shell_active_chan, &channel, &s_shell_electrode)) == ESP_OK &&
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
    ESP_LOGI("MEMCHK", "%s: psram free=%u largest=%u | sram free=%u largest=%u boot_min=%u", stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

static void log_settled_system_snapshot()
{
    log_psram("settled 18s");
#if CONFIG_FREERTOS_USE_TRACE_FACILITY && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    const UBaseType_t count = uxTaskGetNumberOfTasks();
    const UBaseType_t cap = count + 6;
    auto *a0 = static_cast<TaskStatus_t *>(
        heap_caps_calloc(cap, sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto *a1 = static_cast<TaskStatus_t *>(
        heap_caps_calloc(cap, sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!a0 || !a1) {
        heap_caps_free(a0);
        heap_caps_free(a1);
        return;
    }
    configRUN_TIME_COUNTER_TYPE rt0 = 0, rt1 = 0;
    const UBaseType_t n0 = uxTaskGetSystemState(a0, cap, &rt0);
    vTaskDelay(pdMS_TO_TICKS(2000));
    const UBaseType_t n1 = uxTaskGetSystemState(a1, cap, &rt1);
    // The snapshot owns neither the TCB nor pcTaskName. Short-lived camera/audio
    // workers may disappear even while we print the preceding line. Look up
    // known labels under the scheduler lock and only compare handle values.
    static constexpr const char *labels[] = {
        "ipc0", "ipc1", "IDLE0", "IDLE1", "nvs_io", "lvgl", "gfx_render", "swdraw",
        "wifi", "tcpip", "sys_evt", "esp_timer", "Tmr Svc", "ota_worker", "intercom",
        "AudioRender", "afe_feed", "afe_fetch", "audio_recorder_", "svc_display_tou",
        "SvcMgrMain0", "SvcMgrMain1", "SvcMgrMain2", "SvcMgrSec0", "BackendWorker1", "BackendWorker2"
    };
    TaskHandle_t known[std::size(labels)]{};
#if INCLUDE_xTaskGetHandle
    for (size_t i = 0; i < std::size(labels); ++i) {
        if (std::strlen(labels[i]) < configMAX_TASK_NAME_LEN) known[i] = xTaskGetHandle(labels[i]);
    }
#endif
    const uint64_t dt = (rt1 > rt0) ? static_cast<uint64_t>(rt1 - rt0) : 1ULL;
    ESP_LOGI("SYSCHK", "Steady 2s window Tasks=%u (dt=%llu us, %% per single core):",
             (unsigned)n1, (unsigned long long)dt);
    for (UBaseType_t i = 0; i < n1; ++i) {
        const auto &t = a1[i];
        uint32_t prev_rt = 0;
        for (UBaseType_t j = 0; j < n0; ++j) {
            if (a0[j].xTaskNumber == t.xTaskNumber) {
                prev_rt = a0[j].ulRunTimeCounter;
                break;
            }
        }
        const uint64_t d_task = (t.ulRunTimeCounter >= prev_rt) ? (t.ulRunTimeCounter - prev_rt) : 0ULL;
        const unsigned pct10 = static_cast<unsigned>((d_task * 1000ULL) / dt);
        const auto *stk = t.pxStackBase;
        const char *mem = (stk && esp_ptr_internal(stk)) ? "SRAM" : "PSRAM";
#if configTASKLIST_INCLUDE_COREID
        const int core = static_cast<int>(t.xCoreID);
#else
        const int core = -1;
#endif
        if (pct10 >= 5 || strcmp(mem, "SRAM") == 0 || core == 1) {
            char id[20];
            snprintf(id, sizeof(id), "task-%u", (unsigned)t.xTaskNumber);
            const auto *found = std::find(std::begin(known), std::end(known), t.xHandle);
            const char *name = found == std::end(known) ? id : labels[found - known];
            ESP_LOGI("SYSCHK", "  %-16s c=%d p=%2u %-5s hwm=%5u cpu=%3u.%u%%",
                     name, core, (unsigned)t.uxCurrentPriority, mem,
                     (unsigned)t.usStackHighWaterMark, pct10 / 10, pct10 % 10);
        }
    }
    heap_caps_free(a0);
    heap_caps_free(a1);
#endif
}

using namespace esp_brookesia;

static void reset_residual_dma_peripherals_if_soft_boot()
{
    esp_reset_reason_t reason = esp_reset_reason();
    ESP_LOGI("Main", "Boot reset reason=%d", (int)reason);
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
    /* Set default local timezone immediately so FAT timestamps and UI clocks stay aligned even before SNTP starts. */
#ifdef CONFIG_BROOKESIA_SERVICE_SNTP_DEFAULT_TIMEZONE
    setenv("TZ", CONFIG_BROOKESIA_SERVICE_SNTP_DEFAULT_TIMEZONE, 1);
#else
    setenv("TZ", "CST-8", 1);
#endif
    tzset();
    netease_trace::init();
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
    watch_audio::wake_model::init_from_flash();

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
                .priority = 5,
                .stack_size = 10 * 1024,
            },
            {
                .name = "BackendWorker2",
                .core_id = 1,
                .priority = 4,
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
        esp_brookesia::hal::AudioDevice::get_instance().set_speaker_dsp_enabled(watch_config::get().speaker_anti_clip);
        esp_brookesia::hal::AudioDevice::get_instance().set_wakenet_sensitivity(watch_config::get().wake_sensitivity);
        watch_cloud::monitor_history::init();
        watch_ui::init_theme_id(watch_config::get().ui_theme);
        /* Initialize watch alarms & notification center store (NVS internal-SRAM safe). */
        watch_alarm::AlarmManager::get_instance().init();
        /* Initialize persistent voice memo store (NVS internal-SRAM safe). */
        watch_memo::MemoManager::get_instance().init();
        /* Initialize Caiyun Weather service (NVS city list + background refresh). */
        watch_weather::WeatherService::get_instance().init();

        log_psram("before device");
        GeneralServices::get_instance().start_device();
        /* Optional microSD card; media goes to the card when present. */
        storage::mount();
        netease_trace::log_saved_crashes();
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
        status_led::init();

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
        watch_alarm::AlarmManager::get_instance().set_notification_callback(ai_agents_refresh_bt_emote_banner);
        backend_scheduler->post_periodic([] {
            ai_agents_poll_voice_exit(); // Retry accepted end actions; speech completion belongs to the agent.
            if (Display::get_instance().current_screen_name() == "Emote") ai_agents_refresh_bt_emote_banner();
            static int settled_ticks = 0;
            if (++settled_ticks == 9) {
                log_settled_system_snapshot();
            }
            static std::atomic_bool queued{false};
            if (!queued.exchange(true) && !Display::get_instance().send_storage_task([] {
                static uint32_t reported_generation = 0;
                storage::poll_card();
                netease_trace::save_previous();
                if (storage::backfill_unsynced_media_times()) {
                    Display::get_instance().refresh_storage_screens(true);
                }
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
