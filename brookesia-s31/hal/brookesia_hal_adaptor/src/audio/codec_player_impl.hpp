/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <vector>
#include "boost/thread/lock_guard.hpp"
#include "boost/thread/mutex.hpp"
#include "brookesia/hal_adaptor/macro_configs.h"
#include "brookesia/hal_interface/interfaces/audio/codec_player.hpp"

namespace esp_brookesia::hal {

/**
 * @brief Board-backed audio playback HAL interface (obtains codec handle from board manager).
 */
class AudioCodecPlayerImpl : public audio::CodecPlayerIface {
public:
    AudioCodecPlayerImpl();
    ~AudioCodecPlayerImpl();

    bool open(const audio::CodecPlayerIface::Config &config) override;
    void close() override;
    bool set_volume(uint8_t volume) override;
    bool write_data(const uint8_t *data, size_t size) override;

    bool is_pa_on_off_supported() override
    {
        boost::lock_guard<boost::mutex> lock(mutex_);
        return is_pa_control_valid_internal();
    }
    bool set_pa_on_off(bool on) override;
    void set_playback_silenced(bool) override;
    bool is_pa_on() const override
    {
        boost::lock_guard<boost::mutex> lock(mutex_);
        return is_pa_on_;
    }

    bool is_valid() const
    {
        boost::lock_guard<boost::mutex> lock(mutex_);
        return is_codec_valid_internal();
    }

    static void set_speaker_dsp_enabled(bool enabled);
    static bool is_speaker_dsp_enabled();

private:
    void configure_speaker_hpf(uint32_t sample_rate);
    void reset_speaker_hpf();
    float process_speaker_dsp(float x);
    bool setup_codec();
    bool setup_pa_control();

    bool set_volume_internal(uint8_t volume, bool force = false);
    bool set_pa_on_off_internal(bool on, bool force = false);

    bool is_codec_valid_internal() const
    {
        return codec_handles_ != nullptr;
    }

    bool is_codec_opened_internal() const
    {
        return open_count_ != 0;
    }

    bool is_pa_control_valid_internal() const
    {
        return pa_control_gpio_num_ >= 0;
    }

    mutable boost::mutex mutex_;
    boost::mutex pcm_mutex_;
    bool independent_hw_volume_ = false;

    void *codec_handles_ = nullptr;
    uint8_t volume_ = 0;
    uint32_t open_count_ = 0;
    Config open_config_{};

    int pa_control_gpio_num_ = -1;
    bool pa_control_active_level_ = true;
    bool is_pa_on_ = false;
    bool pa_requested_ = true;
    bool pa_silenced_ = false;
    bool speaker_dsp_last_on_ = false;
    float hpf_b0_ = 1.0f;
    float hpf_b1_ = 0.0f;
    float hpf_b2_ = 0.0f;
    float hpf_a1_ = 0.0f;
    float hpf_a2_ = 0.0f;
    float hpf_z1_ = 0.0f;
    float hpf_z2_ = 0.0f;
#if BROOKESIA_HAL_ADAPTOR_AUDIO_MONO_FOLD_STEREO
    std::vector<uint8_t> mono_fold_buf_;
#endif
};

} // namespace esp_brookesia::hal
