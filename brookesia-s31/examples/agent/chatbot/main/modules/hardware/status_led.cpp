#include "modules/hardware/status_led.hpp"

#include <atomic>
#include <cmath>
#include <mutex>

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "modules/config/watch_config.hpp"

namespace status_led {
namespace {

constexpr const char *TAG = "StatusLed";
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
constexpr gpio_num_t kLedGpio = GPIO_NUM_11;
constexpr ledc_mode_t kLedcMode = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t kLedcTimer = LEDC_TIMER_1;
constexpr ledc_channel_t kLedcChannel = LEDC_CHANNEL_1;
constexpr ledc_timer_bit_t kLedcRes = LEDC_TIMER_10_BIT;
constexpr uint32_t kMaxDuty = (1u << 10) - 1u; // 1023
constexpr uint32_t kTickUs = 40000ULL;         // 25 Hz animation tick only when animated
#endif

std::mutex s_mu;
bool s_ready = false;
bool s_enabled = true;
uint32_t s_mask = 0;
int64_t s_pulse_until_us = 0;
int64_t s_anim_epoch_us = 0;
uint32_t s_last_duty = 0xFFFFFFFFu;
esp_timer_handle_t s_timer = nullptr;

void write_duty_locked(uint32_t duty)
{
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    if (!s_ready) return;
    if (duty > kMaxDuty) duty = kMaxDuty;
    if (duty == s_last_duty) return;
    s_last_duty = duty;
    ledc_set_duty(kLedcMode, kLedcChannel, duty);
    ledc_update_duty(kLedcMode, kLedcChannel);
#else
    (void)duty;
#endif
}

uint32_t pct_to_duty(float pct)
{
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    if (pct <= 0.0f) return 0;
    if (pct >= 100.0f) return kMaxDuty;
    // Gentle gamma (~1.6) makes breathing transitions visually linear on KT-0805G.
    const float norm = pct / 100.0f;
    const float curved = norm * std::sqrtf(norm);
    return static_cast<uint32_t>(curved * static_cast<float>(kMaxDuty) + 0.5f);
#else
    (void)pct;
    return 0;
#endif
}

float breath_wave(uint32_t elapsed_ms, uint32_t period_ms, float min_pct, float max_pct)
{
    constexpr float kTwoPi = 6.2831853f;
    const float phase = static_cast<float>(elapsed_ms % period_ms) / static_cast<float>(period_ms);
    const float s = 0.5f - 0.5f * std::cosf(phase * kTwoPi);
    return min_pct + (max_pct - min_pct) * s;
}

void stop_timer_locked()
{
    if (s_timer && esp_timer_is_active(s_timer)) {
        esp_timer_stop(s_timer);
    }
}

void evaluate_locked()
{
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    if (!s_ready) return;
    const int64_t now = esp_timer_get_time();
    if (!s_enabled) {
        stop_timer_locked();
        write_duty_locked(0);
        return;
    }

    const bool pulse_active = (s_pulse_until_us > now);
    uint32_t effective_mask = s_mask;
    if (pulse_active) {
        effective_mask |= (1u << static_cast<uint8_t>(Source::CameraCountdown));
    }

    if (effective_mask == 0) {
        stop_timer_locked();
        write_duty_locked(0);
        return;
    }

    Source winner = Source::Count;
    for (uint8_t i = 0; i < static_cast<uint8_t>(Source::Count); ++i) {
        if ((effective_mask & (1u << i)) != 0) {
            winner = static_cast<Source>(i);
            break;
        }
    }

    bool needs_timer = false;
    uint32_t duty = 0;
    const uint32_t elapsed_ms = static_cast<uint32_t>(
        now > s_anim_epoch_us ? (now - s_anim_epoch_us) / 1000LL : 0);

    switch (winner) {
    case Source::Intercom:
        duty = pct_to_duty(breath_wave(elapsed_ms, 1500, 30.0f, 100.0f));
        needs_timer = true;
        break;
    case Source::CameraCountdown:
        duty = pct_to_duty(100.0f);
        needs_timer = pulse_active; // Timer turns off automatically when pulse expires
        break;
    case Source::CameraRecording: {
        // 0.5 Hz slow REC blink: 420 ms ON, 1580 ms OFF
        const uint32_t m = elapsed_ms % 2000u;
        duty = (m < 420u) ? pct_to_duty(90.0f) : 0;
        needs_timer = true;
        break;
    }
    case Source::VoiceListening:
        // Solid comfortable 80% green — zero timer overhead!
        duty = pct_to_duty(80.0f);
        needs_timer = false;
        break;
    case Source::VoiceSpeaking:
        duty = pct_to_duty(breath_wave(elapsed_ms, 1800, 18.0f, 72.0f));
        needs_timer = true;
        break;
    case Source::AlarmRinging: {
        // Crisp 3 Hz attention blink
        const uint32_t m = elapsed_ms % 333u;
        duty = (m < 150u) ? pct_to_duty(100.0f) : 0;
        needs_timer = true;
        break;
    }
    case Source::SystemUpdating: {
        // Gentle double-blink every 2.5 s (120 on, 140 off, 120 on, 2120 off)
        const uint32_t m = elapsed_ms % 2500u;
        const bool on = (m < 120u) || (m >= 260u && m < 380u);
        duty = on ? pct_to_duty(70.0f) : 0;
        needs_timer = true;
        break;
    }
    default:
        duty = 0;
        needs_timer = false;
        break;
    }

    write_duty_locked(duty);
    if (needs_timer) {
        if (s_timer && !esp_timer_is_active(s_timer)) {
            esp_timer_start_periodic(s_timer, kTickUs);
        }
    } else {
        stop_timer_locked();
    }
#endif
}

void on_timer(void *)
{
    std::lock_guard<std::mutex> lock(s_mu);
    evaluate_locked();
}

} // namespace

void init()
{
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_ready) return;

    ledc_timer_config_t tcfg{};
    tcfg.speed_mode = kLedcMode;
    tcfg.duty_resolution = kLedcRes;
    tcfg.timer_num = kLedcTimer;
    tcfg.freq_hz = 2000;
    tcfg.clk_cfg = LEDC_AUTO_CLK;
    esp_err_t err = ledc_timer_config(&tcfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ledc_timer_config failed: %s", esp_err_to_name(err));
        return;
    }

    ledc_channel_config_t ccfg{};
    ccfg.gpio_num = kLedGpio;
    ccfg.speed_mode = kLedcMode;
    ccfg.channel = kLedcChannel;
    ccfg.intr_type = LEDC_INTR_DISABLE;
    ccfg.timer_sel = kLedcTimer;
    ccfg.duty = 0;
    ccfg.hpoint = 0;
    ccfg.flags.output_invert = 1; // Active-LOW: duty=0 -> GPIO11 HIGH (LED OFF), duty=1023 -> LOW (LED ON)
    err = ledc_channel_config(&ccfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ledc_channel_config failed: %s", esp_err_to_name(err));
        return;
    }

    esp_timer_create_args_t args{};
    args.callback = on_timer;
    args.name = "status_led";
    if (esp_timer_create(&args, &s_timer) != ESP_OK) {
        s_timer = nullptr;
    }

    s_enabled = watch_config::get().status_led_enabled;
    s_anim_epoch_us = esp_timer_get_time();
    s_ready = true;
    s_last_duty = 0xFFFFFFFFu;
    evaluate_locked();
    ESP_LOGI(TAG, "Top green LED (GPIO11, active-LOW LEDC ch1) ready, enabled=%d", s_enabled ? 1 : 0);
#endif
}

void set_enabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_enabled == enabled) return;
    s_enabled = enabled;
    s_anim_epoch_us = esp_timer_get_time();
    evaluate_locked();
}

bool is_enabled()
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_enabled;
}

void set(Source source, bool active)
{
    const uint8_t bit = static_cast<uint8_t>(source);
    if (bit >= static_cast<uint8_t>(Source::Count)) return;
    std::lock_guard<std::mutex> lock(s_mu);
    const uint32_t next = active ? (s_mask | (1u << bit)) : (s_mask & ~(1u << bit));
    if (next == s_mask) return;
    s_mask = next;
    s_anim_epoch_us = esp_timer_get_time();
    evaluate_locked();
}

void pulse(uint32_t duration_ms)
{
    if (duration_ms == 0) return;
    std::lock_guard<std::mutex> lock(s_mu);
    s_pulse_until_us = esp_timer_get_time() + static_cast<int64_t>(duration_ms) * 1000LL;
    evaluate_locked();
}

void clear_camera_lights()
{
    std::lock_guard<std::mutex> lock(s_mu);
    s_pulse_until_us = 0;
    s_mask &= ~((1u << static_cast<uint8_t>(Source::CameraCountdown)) |
                (1u << static_cast<uint8_t>(Source::CameraRecording)) |
                (1u << static_cast<uint8_t>(Source::VoiceListening)));
    evaluate_locked();
}

} // namespace status_led
