/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "boost/thread/condition_variable.hpp"
#include "boost/thread/mutex.hpp"

#include "brookesia/hal_adaptor/macro_configs.h"
#include "brookesia/hal_adaptor/audio/device.hpp"
#include "brookesia/hal_interface/interfaces/audio/codec_player.hpp"
#include "brookesia/hal_interface/interfaces/audio/codec_recorder.hpp"
#include "brookesia/hal_interface/interfaces/audio/processor.hpp"

namespace esp_brookesia::hal {

class AudioProcessorCore {
public:
    AudioProcessorCore(
        std::shared_ptr<audio::CodecPlayerIface> player_iface,
        std::shared_ptr<audio::CodecRecorderIface> recorder_iface,
        AudioProcessorConfig config
    );
    ~AudioProcessorCore();

    bool acquire(audio::PlaybackIface::EventCallback callback = nullptr);
    void release();
    void clear_playback_callback();
    void disable_playback_callback();
    void wait_playback_callbacks();
    bool inside_playback_callback() const;
    bool is_opened() const
    {
        return is_opened_;
    }

    bool play(const std::string &url);
    bool pause();
    bool resume();
    bool stop();
    bool seek(uint64_t byte_pos);
    uint64_t get_stream_size() const;
    bool open_voice_capture();
    void close_voice_capture();
    bool is_voice_capture_active() const
    {
        return voice_capture_active_.load();
    }
    bool read_voice_pcm(int16_t *samples, size_t count, int16_t *reference = nullptr);

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
    std::vector<std::string> get_afe_wake_words();
    bool start_encoder(const audio::EncoderDynamicConfig &config, audio::EncoderIface::Callbacks callbacks);
    int read_encoded_data(uint8_t *data, size_t size);
    void stop_encoder();
    void pause_encoder();
    void resume_encoder();
    void reset_afe_wakeup(bool flush_buffer = true);
    static void set_wakenet_sensitivity_default(int level);
    void apply_wakenet_sensitivity();
    bool has_recorder_handle() const
    {
        return recorder_alive_.load(std::memory_order_acquire);
    }
    bool force_close_recorder();
    bool is_encoder_started() const
    {
        return is_encoder_started_;
    }
    bool is_encoder_paused() const
    {
        return is_encoder_paused_;
    }

    bool start_decoder(const audio::DecoderDynamicConfig &config);
    void stop_decoder();
    bool is_decoder_started() const
    {
        return is_decoder_started_;
    }
    bool feed_decoder_data(const uint8_t *data, size_t size);
#else
    bool is_encoder_started() const
    {
        return false;
    }
    bool has_recorder_handle() const
    {
        return false;
    }
    bool force_close_recorder()
    {
        return true;
    }
    void reset_afe_wakeup(bool = true) {}
    static void set_wakenet_sensitivity_default(int) {}
    void apply_wakenet_sensitivity() {}
#endif

private:
    bool open_common(audio::PlaybackIface::EventCallback callback);
    void close_common();
    void on_playback_event(uint8_t state);
#if BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE
    void reset_rx_decimator();
    bool read_and_decimate_48k_to_16k(uint8_t *data, size_t size);
#endif
#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
    void on_recorder_event(void *event);
    void on_recorder_input_data(const uint8_t *data, size_t size);
    void emit_afe_event(audio::AfeEvent event);
#endif

    std::shared_ptr<audio::CodecPlayerIface> player_iface_;
    std::shared_ptr<audio::CodecRecorderIface> recorder_iface_;
    AudioProcessorConfig config_;

    mutable std::mutex mutex_;
    size_t open_ref_count_ = 0;
    // SDK close waits for its event thread; callbacks must not take mutex_.
    boost::mutex playback_callback_mutex_;
    boost::condition_variable playback_callback_condition_;
    size_t playback_callbacks_in_flight_ = 0;
    audio::PlaybackIface::EventCallback playback_callback_;
    struct PlaybackCallbackFrame {
        const AudioProcessorCore *owner;
        PlaybackCallbackFrame *previous;
    };
    inline static thread_local PlaybackCallbackFrame *playback_callback_frame_ = nullptr;
#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
    audio::EncoderIface::Callbacks encoder_callbacks_;
#endif

    void *playback_handle_ = nullptr;
    std::atomic_bool voice_capture_active_ = false;
#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
    // Serializes recorder ownership and FIFO reads, independently of AFE callbacks.
    std::mutex recorder_mutex_;
    void *recorder_handle_ = nullptr;
    audio::EncoderDynamicConfig recorder_config_{};
    bool recorder_parked_ = false;
    void *feeder_handle_ = nullptr;
#endif
    std::atomic_bool is_opened_ = false;
#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
    std::atomic_bool recorder_alive_ = false;
    std::atomic_bool is_encoder_started_ = false;
    std::atomic_bool is_encoder_paused_ = false;
    std::atomic_bool is_decoder_started_ = false;
    std::string afe_model_partition_label_;
    std::string afe_mn_language_;
#endif
#if BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE
    static constexpr size_t kDecimTaps = 21;
    static constexpr size_t kDecimHist = kDecimTaps - 1;
    static constexpr size_t kDecimSlots = 2; /* 2 x 32-bit I2S slots (Left + Right) */
    static constexpr size_t kDecimMaxOutFrames = 128;
    static constexpr size_t kDecimMaxInFrames = kDecimMaxOutFrames * 3;
    bool decimate_48k_to_16k_ = false;
    float wake_hpf_x1_ = 0.0f;
    float wake_hpf_y1_ = 0.0f;
    int32_t decim_buf_[(kDecimHist + kDecimMaxInFrames) * kDecimSlots]{};
    uint32_t rx_cal_frames_ = 0;
    bool rx_cal_logged_ = false;
    int32_t rx_cal_peak_[4]{};
    uint64_t rx_cal_sum_sq_[4]{};
    int64_t rx_cal_cross_13_ = 0;
#endif
};

class AudioPlaybackImpl: public audio::PlaybackIface {
public:
    explicit AudioPlaybackImpl(std::shared_ptr<AudioProcessorCore> core);
    ~AudioPlaybackImpl() override;

    bool open(EventCallback callback) override;
    void close() override;
    bool play(const std::string &url) override;
    bool pause() override;
    bool resume() override;
    bool stop() override;
    bool seek(uint64_t byte_pos) override;
    uint64_t get_stream_size() const override;
    bool is_opened() const override
    {
        return lifecycle_->opened;
    }

private:
    struct Lifecycle {
        boost::mutex mutex;
        boost::condition_variable condition;
        std::atomic_bool opened = false;
        bool opening = false;
        bool closing = false;
        bool acquired = false;
        bool worker_active = false;
    };
    static void run_close_worker(std::shared_ptr<Lifecycle> lifecycle, std::shared_ptr<AudioProcessorCore> core);
    inline static thread_local Lifecycle *active_close_lifecycle_ = nullptr;
    std::shared_ptr<AudioProcessorCore> core_;
    std::shared_ptr<Lifecycle> lifecycle_ = std::make_shared<Lifecycle>();
};

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
class AudioEncoderImpl: public audio::EncoderIface {
public:
    explicit AudioEncoderImpl(std::shared_ptr<AudioProcessorCore> core);
    ~AudioEncoderImpl() override;

    std::vector<std::string> get_afe_wake_words() override;
    bool start(const audio::EncoderDynamicConfig &config, Callbacks callbacks) override;
    int read_encoded_data(uint8_t *data, size_t size) override;
    void stop() override;
    void pause() override;
    void resume() override;
    bool is_started() const override;
    bool is_paused() const override;

private:
    std::shared_ptr<AudioProcessorCore> core_;
};

class AudioDecoderImpl: public audio::DecoderIface {
public:
    explicit AudioDecoderImpl(std::shared_ptr<AudioProcessorCore> core);
    ~AudioDecoderImpl() override;

    bool start(const audio::DecoderDynamicConfig &config) override;
    void stop() override;
    bool is_started() const override;
    bool feed_data(const uint8_t *data, size_t size) override;

private:
    std::shared_ptr<AudioProcessorCore> core_;
};
#endif

} // namespace esp_brookesia::hal
