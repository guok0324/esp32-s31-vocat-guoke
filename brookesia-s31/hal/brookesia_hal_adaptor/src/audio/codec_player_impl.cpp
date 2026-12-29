/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/hal_adaptor/macro_configs.h"
#if !BROOKESIA_HAL_ADAPTOR_AUDIO_CODEC_PLAYER_IMPL_ENABLE_DEBUG_LOG
#   define BROOKESIA_LOG_DISABLE_DEBUG_TRACE 1
#endif
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>
#include "esp_board_manager_includes.h"
#include "brookesia/hal_adaptor/board_manager.h"
#include "private/utils.hpp"
#include "codec_player_impl.hpp"

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_CODEC_PLAYER_IMPL
#include "driver/gpio.h"
#include "esp_codec_dev.h"

namespace esp_brookesia::hal {

constexpr uint8_t VOLUME_DEFAULT = 75;
constexpr uint8_t VOLUME_MIN = 0;
constexpr uint8_t VOLUME_MAX = 100;
constexpr bool PA_CONTROL_STATE_DEFAULT = false;

namespace {
esp_codec_dev_handle_t get_codec_handle(void *handles)
{
    return reinterpret_cast<dev_audio_codec_handles_t *>(handles)->codec_dev;
}

std::atomic<bool> s_speaker_dsp_enabled{true};

} // namespace

void AudioCodecPlayerImpl::set_speaker_dsp_enabled(bool enabled)
{
    s_speaker_dsp_enabled.store(enabled, std::memory_order_release);
}

bool AudioCodecPlayerImpl::is_speaker_dsp_enabled()
{
    return s_speaker_dsp_enabled.load(std::memory_order_acquire);
}

void AudioCodecPlayerImpl::configure_speaker_hpf(uint32_t sample_rate)
{
    reset_speaker_hpf();
    if (sample_rate < 8000) {
        hpf_b0_ = 1.0f;
        hpf_b1_ = hpf_b2_ = hpf_a1_ = hpf_a2_ = 0.0f;
        return;
    }
    // 2nd-order Butterworth 180 Hz high-pass filter (Q = 1/sqrt(2)):
    // Flat 0 dB passband across 300 Hz..20 kHz while stripping unradiated <180 Hz
    // sub-bass excursion spikes that cause 20 mm micro-speaker bottoming-out & shell buzz.
    constexpr float kFc = 180.0f;
    constexpr float kTwoPi = 6.28318530718f;
    constexpr float kInvSqrt2 = 0.70710678118f;
    const float w0 = kTwoPi * kFc / static_cast<float>(sample_rate);
    const float cs = std::cos(w0);
    const float sn = std::sin(w0);
    const float alpha = sn * kInvSqrt2;
    const float a0 = 1.0f + alpha;
    const float b0 = (1.0f + cs) * 0.5f / a0;
    hpf_b0_ = b0;
    hpf_b1_ = -(1.0f + cs) / a0;
    hpf_b2_ = b0;
    hpf_a1_ = (-2.0f * cs) / a0;
    hpf_a2_ = (1.0f - alpha) / a0;
}

void AudioCodecPlayerImpl::reset_speaker_hpf()
{
    hpf_z1_ = 0.0f;
    hpf_z2_ = 0.0f;
}

float AudioCodecPlayerImpl::process_speaker_dsp(float x)
{
    // Direct Form II Transposed 2nd-order Butterworth HPF
    const float y = hpf_b0_ * x + hpf_z1_;
    hpf_z1_ = hpf_b1_ * x - hpf_a1_ * y + hpf_z2_;
    hpf_z2_ = hpf_b2_ * x - hpf_a2_ * y;

    // C1-smooth transparent soft-knee peak limiter:
    // 100% linear unity pass-through below +/-0.72 (-2.85 dBFS);
    // smoothly rounds peaks toward +/-0.90 (-0.92 dBFS) ceiling to prevent PA/cone clipping.
    constexpr float kKnee = 0.72f;
    constexpr float kMargin = 0.18f; // ceiling = 0.72 + 0.18 = 0.90
    const float ax = std::fabs(y);
    if (ax <= kKnee) {
        return y;
    }
    const float excess = ax - kKnee;
    const float lim = kKnee + (kMargin * excess) / (kMargin + excess);
    return y < 0.0f ? -lim : lim;
}

AudioCodecPlayerImpl::AudioCodecPlayerImpl()
    : audio::CodecPlayerIface()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    boost::lock_guard<boost::mutex> lock(mutex_);

    volume_ = VOLUME_DEFAULT;

    BROOKESIA_CHECK_FALSE_EXIT(setup_codec(), "Failed to setup codec");
    BROOKESIA_CHECK_FALSE_EXIT(setup_pa_control(), "Failed to setup PA control");
}

AudioCodecPlayerImpl::~AudioCodecPlayerImpl()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    close();

    if (is_codec_valid_internal()) {
        auto ret = brookesia_hal_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(ret, {}, { BROOKESIA_LOGE("Failed to deinit codec DAC"); });
    }
}

bool AudioCodecPlayerImpl::open(const audio::CodecPlayerIface::Config &config)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: config(%1%)", config);

    boost::lock_guard<boost::mutex> lock(mutex_);
    boost::lock_guard<boost::mutex> pcm_lock(pcm_mutex_);

    if (is_codec_opened_internal()) {
        if (config.bits != open_config_.bits || config.channels != open_config_.channels ||
                config.sample_rate != open_config_.sample_rate) {
            BROOKESIA_LOGE("Shared audio output format does not match the open codec");
            return false;
        }
        ++open_count_;
        return true;
    }

    BROOKESIA_CHECK_FALSE_RETURN(is_codec_valid_internal(), false, "Codec is not initialized");

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_codec_dev_sample_info_t sample_info = {
        .bits_per_sample = config.bits,
        .channel = config.channels,
        .sample_rate = config.sample_rate,
    };
#pragma GCC diagnostic pop
    auto ret = esp_codec_dev_open(get_codec_handle(codec_handles_), &sample_info);
    BROOKESIA_CHECK_FALSE_RETURN(ret == ESP_CODEC_DEV_OK, false, "Failed to open codec: %1%", ret);

    open_config_ = config;
    open_count_ = 1;
    configure_speaker_hpf(config.sample_rate);
    speaker_dsp_last_on_ = is_speaker_dsp_enabled();
    BROOKESIA_LOGI(
        "Audio DAC opened: %1% Hz, %2%-bit, %3% ch (mono_fold=%4%, spk_dsp=%5%)",
        config.sample_rate, config.bits, config.channels,
        BROOKESIA_HAL_ADAPTOR_AUDIO_MONO_FOLD_STEREO ? "on" : "off",
        speaker_dsp_last_on_ ? "on" : "off"
    );
    if (!set_volume_internal(volume_, true)) {
        esp_codec_dev_close(get_codec_handle(codec_handles_));
        open_count_ = 0;
        return false;
    }

    return true;
}

void AudioCodecPlayerImpl::close()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    boost::lock_guard<boost::mutex> lock(mutex_);
    boost::lock_guard<boost::mutex> pcm_lock(pcm_mutex_);

    if (!is_codec_opened_internal()) {
        BROOKESIA_LOGD("Codec is not opened, skip");
        return;
    }

    if (--open_count_ == 0) {
        reset_speaker_hpf();
        if (is_pa_control_valid_internal()) {
            (void)set_pa_on_off_internal(false, false);
        }
        auto ret = esp_codec_dev_close(get_codec_handle(codec_handles_));
        BROOKESIA_CHECK_FALSE_EXECUTE(ret == ESP_CODEC_DEV_OK, {}, { BROOKESIA_LOGE("Failed to close codec: %1%", ret); });
    }
}

bool AudioCodecPlayerImpl::set_volume(uint8_t volume)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: volume(%1%)", volume);

    boost::lock_guard<boost::mutex> lock(mutex_);
    std::unique_lock pcm_lock(pcm_mutex_, std::defer_lock);
    if (!independent_hw_volume_) pcm_lock.lock();
    return set_volume_internal(volume, false);
}

bool AudioCodecPlayerImpl::set_pa_on_off(bool on)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: on(%1%)", on);

    boost::lock_guard<boost::mutex> lock(mutex_);

    pa_requested_ = on;
    return set_pa_on_off_internal(pa_requested_ && volume_ > 0 && !pa_silenced_, false);
}

void AudioCodecPlayerImpl::set_playback_silenced(bool silenced)
{
    boost::lock_guard<boost::mutex> lock(mutex_);
    if (!is_pa_control_valid_internal() || pa_silenced_ == silenced) {
        return;
    }
    if (set_pa_on_off_internal(pa_requested_ && volume_ > 0 && !silenced, false)) {
        pa_silenced_ = silenced;
    }
}

bool AudioCodecPlayerImpl::write_data(const uint8_t *data, size_t size)
{
    // BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    boost::lock_guard<boost::mutex> pcm_lock(pcm_mutex_);

    BROOKESIA_CHECK_FALSE_RETURN(is_codec_opened_internal(), false, "Codec is not opened");
    BROOKESIA_CHECK_NULL_RETURN(data, false, "Invalid audio data");

    uint8_t *tx_ptr = const_cast<uint8_t *>(data);
#if BROOKESIA_HAL_ADAPTOR_AUDIO_MONO_FOLD_STEREO
    const bool dsp_on = is_speaker_dsp_enabled();
    if (dsp_on != speaker_dsp_last_on_) {
        reset_speaker_hpf();
        speaker_dsp_last_on_ = dsp_on;
    }
    if (size > 0 && open_config_.channels == 2) {
        if (open_config_.bits == 32 && (size % 8 == 0)) {
            if (mono_fold_buf_.size() < size) {
                mono_fold_buf_.resize(size);
            }
            const auto *in32 = reinterpret_cast<const int32_t *>(data);
            auto *out32 = reinterpret_cast<int32_t *>(mono_fold_buf_.data());
            const size_t frames = size / 8;
            if (dsp_on) {
                constexpr float kInv2P31 = 1.0f / 2147483648.0f;
                constexpr float kScale32 = 2147483520.0f;
                for (size_t i = 0; i < frames; ++i) {
                    const int32_t l = in32[2 * i];
                    const int32_t r = in32[2 * i + 1];
                    const int32_t m = (l >> 1) + (r >> 1) + (l & r & 1);
                    const float y = process_speaker_dsp(static_cast<float>(m) * kInv2P31);
                    const int32_t s = static_cast<int32_t>(std::clamp(y, -1.0f, 1.0f) * kScale32);
                    out32[2 * i] = s;
                    out32[2 * i + 1] = s;
                }
            } else {
                for (size_t i = 0; i < frames; ++i) {
                    const int32_t l = in32[2 * i];
                    const int32_t r = in32[2 * i + 1];
                    /* Overflow-free exact rounded (L + R) / 2 written identically to DACL & DACR
                       so single Left-DAC speaker gets both channels and ES8389 DACR AEC ref matches. */
                    const int32_t m = (l >> 1) + (r >> 1) + (l & r & 1);
                    out32[2 * i] = m;
                    out32[2 * i + 1] = m;
                }
            }
            tx_ptr = mono_fold_buf_.data();
        } else if (open_config_.bits == 16 && (size % 4 == 0)) {
            if (mono_fold_buf_.size() < size) {
                mono_fold_buf_.resize(size);
            }
            const auto *in16 = reinterpret_cast<const int16_t *>(data);
            auto *out16 = reinterpret_cast<int16_t *>(mono_fold_buf_.data());
            const size_t frames = size / 4;
            if (dsp_on) {
                constexpr float kInv2P15 = 1.0f / 32768.0f;
                for (size_t i = 0; i < frames; ++i) {
                    const int32_t m = (static_cast<int32_t>(in16[2 * i]) + static_cast<int32_t>(in16[2 * i + 1])) >> 1;
                    const float y = process_speaker_dsp(static_cast<float>(m) * kInv2P15);
                    const int16_t s = static_cast<int16_t>(std::clamp<int32_t>(
                        static_cast<int32_t>(y * 32767.0f), INT16_MIN, INT16_MAX));
                    out16[2 * i] = s;
                    out16[2 * i + 1] = s;
                }
            } else {
                for (size_t i = 0; i < frames; ++i) {
                    const int32_t m = (static_cast<int32_t>(in16[2 * i]) + static_cast<int32_t>(in16[2 * i + 1])) >> 1;
                    const int16_t s = static_cast<int16_t>(m);
                    out16[2 * i] = s;
                    out16[2 * i + 1] = s;
                }
            }
            tx_ptr = mono_fold_buf_.data();
        }
    }
#endif

    auto ret = esp_codec_dev_write(get_codec_handle(codec_handles_), tx_ptr, size);
    BROOKESIA_CHECK_FALSE_RETURN(ret == ESP_CODEC_DEV_OK, false, "Failed to write audio data: %1%", ret);

    return true;
}

bool AudioCodecPlayerImpl::setup_codec()
{
    esp_brookesia::hal::detail::LifecycleGuard lifecycle_guard;
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!brookesia_hal_board_manager_check_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC)) {
        BROOKESIA_LOGW("Audio DAC device not found, skip");
        return false;
    }

    auto ret = brookesia_hal_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to init codec DAC");

    ret = brookesia_hal_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_DAC, &codec_handles_);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to get handles");
    BROOKESIA_CHECK_NULL_RETURN(codec_handles_, false, "Failed to get handles");

    dev_audio_codec_config_t *config = nullptr;
    if (brookesia_hal_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_AUDIO_DAC,
            reinterpret_cast<void **>(&config)) == ESP_OK && config != nullptr && config->chip != nullptr) {
        // ES8389 gain uses I2C, independent of its blocking I2S writes.
        independent_hw_volume_ = std::strcmp(config->chip, "es8389") == 0;
    }
    return true;
}

bool AudioCodecPlayerImpl::setup_pa_control()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    dev_audio_codec_config_t *config = nullptr;
    auto ret = brookesia_hal_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_AUDIO_DAC, reinterpret_cast<void **>(&config));
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to get audio DAC config");
    BROOKESIA_CHECK_NULL_RETURN(config, false, "Failed to get audio DAC config");

    if (config->pa_cfg.port < 0) {
        BROOKESIA_LOGW("PA control GPIO not configured, skip");
        return true;
    }
    pa_control_gpio_num_ = config->pa_cfg.port;
    pa_control_active_level_ = config->pa_cfg.active_level;

    // Force turn off PA
    BROOKESIA_CHECK_FALSE_RETURN(set_pa_on_off_internal(PA_CONTROL_STATE_DEFAULT, true), false, "Failed to turn off PA");

    return true;
}

bool AudioCodecPlayerImpl::set_volume_internal(uint8_t volume, bool force)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: volume(%1%), force(%2%)", volume, force);

    BROOKESIA_CHECK_FALSE_RETURN(is_codec_valid_internal(), false, "Codec is not initialized");

    // Clamp target volume to [VOLUME_MIN, VOLUME_MAX]
    auto volume_clamped = std::clamp<uint8_t>(volume, VOLUME_MIN, VOLUME_MAX);
    if (volume_clamped != volume) {
        BROOKESIA_LOGW(
            "Target volume(%1%) is out of range [%2%, %3%], clamp to %4%", volume, VOLUME_MIN, VOLUME_MAX, volume_clamped
        );
    }

    if (is_pa_control_valid_internal() && volume_clamped == 0 &&
            !set_pa_on_off_internal(false, force)) {
        return false;
    }

    if (is_codec_opened_internal()) {
        auto ret = esp_codec_dev_set_out_vol(get_codec_handle(codec_handles_), volume_clamped);
        BROOKESIA_CHECK_FALSE_RETURN(ret == ESP_CODEC_DEV_OK, false, "Failed to set volume value: %1%", ret);
    } else if (!force && (volume_clamped == volume_)) {
        BROOKESIA_LOGD("Volume is already %1%, skip", volume_clamped);
        return true;
    } else {
        BROOKESIA_LOGW("Codec is not opened, deferred target volume");
    }

    volume_ = volume_clamped;
    if (volume_ > 0 && is_pa_control_valid_internal() &&
            !set_pa_on_off_internal(pa_requested_ && !pa_silenced_, force)) {
        return false;
    }

    BROOKESIA_LOGI("Set volume: %1%", volume_);

    return true;
}

bool AudioCodecPlayerImpl::set_pa_on_off_internal(bool on, bool force)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: on(%1%), force(%2%)", on, force);

    BROOKESIA_CHECK_FALSE_RETURN(is_pa_control_valid_internal(), false, "PA control is not initialized");

    if (!force && (on == is_pa_on_)) {
        BROOKESIA_LOGD("PA state is already %1%, skip", on ? "on" : "off");
        return true;
    }

    auto ret = gpio_set_level(
                   static_cast<gpio_num_t>(pa_control_gpio_num_),
                   on ? pa_control_active_level_ : !pa_control_active_level_
               );
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to set PA control GPIO level");

    is_pa_on_ = on;
    if (!is_pa_on_) {
        reset_speaker_hpf();
    }

    BROOKESIA_LOGI("Set PA state: %1%", is_pa_on_ ? "on" : "off");

    return true;
}

} // namespace esp_brookesia::hal
#endif // BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_CODEC_PLAYER_IMPL
