/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/hal_adaptor/macro_configs.h"
#if !BROOKESIA_HAL_ADAPTOR_AUDIO_PROCESSOR_IMPL_ENABLE_DEBUG_LOG
#   define BROOKESIA_LOG_DISABLE_DEBUG_TRACE 1
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include "boost/thread.hpp"

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
#   include <cstdlib>
#   include "esp_gmf_afe.h"
#   include "model_path.h"
#endif
#include "brookesia/lib_utils/function_guard.hpp"
#include "private/utils.hpp"
#include "processor_impl.hpp"
#include "processor_type_converter.hpp"

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_IMPL

namespace esp_brookesia::hal {

constexpr size_t PLAYBACK_CLOSE_THREAD_STACK_SIZE = 8 * 1024;

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
constexpr size_t GET_WAKE_WORDS_THREAD_STACK_SIZE = 5 * 1024;
constexpr size_t RECORDER_THREAD_STACK_SIZE = 5 * 1024;

namespace {

bool audio_recorder_open_wrapper(const audio_recorder_config_t *config, audio_recorder_handle_t *recorder_handle)
{
    BROOKESIA_LOG_TRACE_GUARD();

    esp_err_t recorder_open_result = ESP_OK;
    auto recorder_open_func = [&]() {
        BROOKESIA_LOG_TRACE_GUARD();
        recorder_open_result = audio_recorder_open(const_cast<audio_recorder_config_t *>(config), recorder_handle);
    };
    if (!lib_utils::ThreadConfig::check_stack_cache_safe()) {
        BROOKESIA_THREAD_CONFIG_GUARD({
            .stack_size = RECORDER_THREAD_STACK_SIZE,
            .stack_in_ext = false,
        });
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            boost::thread(recorder_open_func).join(), false, "Failed to open recorder in new thread"
        );
    } else {
        recorder_open_func();
    }
    BROOKESIA_CHECK_ESP_ERR_RETURN(recorder_open_result, false, "Failed to open recorder");

    return true;
}

bool audio_recorder_close_wrapper(audio_recorder_handle_t recorder_handle)
{
    BROOKESIA_LOG_TRACE_GUARD();

    esp_err_t recorder_close_result = ESP_OK;
    auto recorder_close_func = [&]() {
        BROOKESIA_LOG_TRACE_GUARD();
        recorder_close_result = audio_recorder_close(recorder_handle);
    };
    if (!lib_utils::ThreadConfig::check_stack_cache_safe()) {
        BROOKESIA_THREAD_CONFIG_GUARD({
            .stack_size = RECORDER_THREAD_STACK_SIZE,
            .stack_in_ext = false,
        });
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            boost::thread(recorder_close_func).join(), false, "Failed to close recorder in new thread"
        );
    } else {
        recorder_close_func();
    }
    BROOKESIA_CHECK_ESP_ERR_RETURN(recorder_close_result, false, "Failed to close recorder");

    return true;
}

void set_recorder_afe_suspended(audio_recorder_handle_t recorder, bool suspended, bool rearm_wakenet = false)
{
    esp_gmf_afe_manager_handle_t afe = nullptr;
    if (audio_recorder_get_afe_manager_handle(recorder, &afe) == ESP_OK) {
        if (rearm_wakenet) {
            esp_gmf_afe_manager_enable_features(afe, ESP_AFE_FEATURE_WAKENET, true);
        }
        esp_gmf_afe_manager_suspend(afe, suspended);
    }
}

std::atomic<int> s_wakenet_sensitivity{0}; // 0=standard(0.63, default), 1=high(0.58), 2=ultra(0.55)

float wakenet_threshold_for_level(int level)
{
    switch (level) {
    case 1:  return 0.58f; // high sensitivity
    case 2:  return 0.55f; // ultra sensitivity
    default: return 0.63f; // standard sensitivity (default)
    }
}

void apply_recorder_wakenet_sensitivity(audio_recorder_handle_t recorder)
{
    if (!recorder) return;
    esp_gmf_afe_manager_handle_t afe = nullptr;
    if (audio_recorder_get_afe_manager_handle(recorder, &afe) == ESP_OK && afe != nullptr) {
        const int lvl = s_wakenet_sensitivity.load(std::memory_order_acquire);
        const float thr = wakenet_threshold_for_level(lvl);
        const auto ret = esp_gmf_afe_manager_set_wakenet_threshold(afe, thr);
        BROOKESIA_LOGI("WakeNet sensitivity applied: level=%1% thr=%2% ret=%3%", lvl, thr, static_cast<int>(ret));
    }
}

} // namespace
#endif

AudioProcessorCore::AudioProcessorCore(
    std::shared_ptr<audio::CodecPlayerIface> player_iface,
    std::shared_ptr<audio::CodecRecorderIface> recorder_iface,
    AudioProcessorConfig config
)
    : player_iface_(std::move(player_iface))
    , recorder_iface_(std::move(recorder_iface))
    , config_(std::move(config))
{
}

AudioProcessorCore::~AudioProcessorCore()
{
    clear_playback_callback();
#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
    stop_encoder();
    stop_decoder();
#endif

    std::lock_guard lock(mutex_);
    open_ref_count_ = 0;
    close_common();
}

bool AudioProcessorCore::acquire(audio::PlaybackIface::EventCallback callback)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    std::lock_guard lock(mutex_);
    if (is_opened_) {
        if (callback) {
            std::lock_guard callback_lock(playback_callback_mutex_);
            playback_callback_ = std::move(callback);
        }
        open_ref_count_++;
        return true;
    }

    BROOKESIA_CHECK_FALSE_RETURN(open_common(std::move(callback)), false, "Failed to open audio processor core");
    open_ref_count_ = 1;

    return true;
}

void AudioProcessorCore::release()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    std::lock_guard lock(mutex_);
    if (open_ref_count_ == 0) {
        return;
    }

    open_ref_count_--;
    if (open_ref_count_ == 0) {
        close_common();
    }
}

void AudioProcessorCore::clear_playback_callback()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    disable_playback_callback();
    wait_playback_callbacks();
}

void AudioProcessorCore::disable_playback_callback()
{
    audio::PlaybackIface::EventCallback previous;
    {
        boost::lock_guard lock(playback_callback_mutex_);
        previous = std::move(playback_callback_);
    }
}

void AudioProcessorCore::wait_playback_callbacks()
{
    boost::unique_lock lock(playback_callback_mutex_);
    // Drain before taking the lifecycle lock: a callback may still use the HAL.
    playback_callback_condition_.wait(lock, [this]() {
        return playback_callbacks_in_flight_ == 0;
    });
}

bool AudioProcessorCore::inside_playback_callback() const
{
    for (auto *frame = playback_callback_frame_; frame != nullptr; frame = frame->previous) {
        if (frame->owner == this) {
            return true;
        }
    }
    return false;
}

#if BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE
void AudioProcessorCore::reset_rx_decimator()
{
    std::memset(decim_buf_, 0, sizeof(decim_buf_));
    wake_hpf_x1_ = 0.0f;
    wake_hpf_y1_ = 0.0f;
    rx_cal_frames_ = 0;
    rx_cal_logged_ = false;
    std::memset(rx_cal_peak_, 0, sizeof(rx_cal_peak_));
    std::memset(rx_cal_sum_sq_, 0, sizeof(rx_cal_sum_sq_));
    rx_cal_cross_13_ = 0;
}

bool AudioProcessorCore::read_and_decimate_48k_to_16k(uint8_t *data, size_t size)
{
    /* 21-tap linear-phase Hamming low-pass FIR (fc=6.8 kHz @ 48 kHz, Q15 exact sum = 32768).
       Hardware calibration confirmed ES8389 32-bit 2-ch RX carries two 32-bit signed PCM slots
       whose upper 16 bits hold the active audio samples. Pre-shifting newly arrived 32-bit
       slots to signed 16-bit range lets the entire 21-tap symmetric FIR execute in single-cycle
       32-bit RV32IM multiply-accumulate (max |acc| <= 32768 * 42312 = 1.386e9 < INT32_MAX),
       eliminating 64-bit software multiply overhead on Core 1. */
    static constexpr int32_t kFirCoeff[kDecimTaps] = {
        42, 117, 162, -21, -558, -1085, -722, 1276, 4641, 7903, 9258,
        7903, 4641, 1276, -722, -1085, -558, -21, 162, 117, 42
    };
    constexpr size_t kFrameBytes = kDecimSlots * sizeof(int32_t); /* 8 bytes = 2 x 32-bit slots */
    if (size == 0) {
        return true;
    }
    if ((size % kFrameBytes) != 0) {
        return recorder_iface_->read_data(data, size);
    }

    auto *out32 = reinterpret_cast<int32_t *>(data);
    size_t remaining_out = size / kFrameBytes;
    while (remaining_out > 0) {
        const size_t chunk_out = std::min(remaining_out, kDecimMaxOutFrames);
        const size_t chunk_in = chunk_out * 3;
        int32_t *in_samples = decim_buf_ + kDecimHist * kDecimSlots;
        auto *in_dst = reinterpret_cast<uint8_t *>(in_samples);
        if (!recorder_iface_->read_data(in_dst, chunk_in * kFrameBytes)) {
            return false;
        }
        const size_t new_words = chunk_in * kDecimSlots;
        for (size_t k = 0; k < new_words; ++k) {
            in_samples[k] >>= 16;
        }

        static_assert(kDecimSlots == 2, "Unrolled 48k->16k FIR assumes 2 I2S RX slots");
        for (size_t j = 0; j < chunk_out; ++j) {
            const int32_t *p = decim_buf_ + j * 6;
            int32_t acc0 = p[20] * kFirCoeff[10];
            int32_t acc1 = p[21] * kFirCoeff[10];
            acc0 += (p[0]  + p[40]) * kFirCoeff[0];
            acc1 += (p[1]  + p[41]) * kFirCoeff[0];
            acc0 += (p[2]  + p[38]) * kFirCoeff[1];
            acc1 += (p[3]  + p[39]) * kFirCoeff[1];
            acc0 += (p[4]  + p[36]) * kFirCoeff[2];
            acc1 += (p[5]  + p[37]) * kFirCoeff[2];
            acc0 += (p[6]  + p[34]) * kFirCoeff[3];
            acc1 += (p[7]  + p[35]) * kFirCoeff[3];
            acc0 += (p[8]  + p[32]) * kFirCoeff[4];
            acc1 += (p[9]  + p[33]) * kFirCoeff[4];
            acc0 += (p[10] + p[30]) * kFirCoeff[5];
            acc1 += (p[11] + p[31]) * kFirCoeff[5];
            acc0 += (p[12] + p[28]) * kFirCoeff[6];
            acc1 += (p[13] + p[29]) * kFirCoeff[6];
            acc0 += (p[14] + p[26]) * kFirCoeff[7];
            acc1 += (p[15] + p[27]) * kFirCoeff[7];
            acc0 += (p[16] + p[24]) * kFirCoeff[8];
            acc1 += (p[17] + p[25]) * kFirCoeff[8];
            acc0 += (p[18] + p[22]) * kFirCoeff[9];
            acc1 += (p[19] + p[23]) * kFirCoeff[9];
            const int32_t s0 = std::clamp<int32_t>((acc0 + 16384) >> 15, INT16_MIN, INT16_MAX);
            const int32_t s1 = std::clamp<int32_t>((acc1 + 16384) >> 15, INT16_MIN, INT16_MAX);
            out32[j * 2]     = static_cast<int32_t>(static_cast<uint32_t>(s0) << 16);
            out32[j * 2 + 1] = static_cast<int32_t>(static_cast<uint32_t>(s1) << 16);
        }

        if (!rx_cal_logged_) {
            for (size_t j = 0; j < chunk_out; ++j) {
                const auto *lanes = reinterpret_cast<const int16_t *>(out32 + j * kDecimSlots);
                for (size_t l = 0; l < 4; ++l) {
                    const int32_t v = lanes[l];
                    const int32_t abs_v = v < 0 ? -v : v;
                    if (abs_v > rx_cal_peak_[l]) {
                        rx_cal_peak_[l] = abs_v;
                    }
                    rx_cal_sum_sq_[l] += static_cast<uint64_t>(static_cast<int64_t>(v) * v);
                }
                rx_cal_cross_13_ += static_cast<int64_t>(lanes[1]) * static_cast<int64_t>(lanes[3]);
            }
        }

        std::memmove(
            decim_buf_,
            decim_buf_ + chunk_in * kDecimSlots,
            kDecimHist * kDecimSlots * sizeof(int32_t)
        );
        out32 += chunk_out * kDecimSlots;
        remaining_out -= chunk_out;

        if (!rx_cal_logged_) {
            rx_cal_frames_ += static_cast<uint32_t>(chunk_out);
            if (rx_cal_frames_ >= 16000) {
                rx_cal_logged_ = true;
                uint32_t rms[4]{};
                for (size_t l = 0; l < 4; ++l) {
                    rms[l] = static_cast<uint32_t>(std::sqrt(static_cast<double>(rx_cal_sum_sq_[l]) / rx_cal_frames_));
                }
                const double denom = std::sqrt(
                    static_cast<double>(rx_cal_sum_sq_[1]) * static_cast<double>(rx_cal_sum_sq_[3]));
                const int corr_pct = denom > 1.0
                    ? static_cast<int>(std::lround((static_cast<double>(rx_cal_cross_13_) / denom) * 100.0))
                    : 0;
                BROOKESIA_LOGI(
                    "RX 48k->16k 32-bit slot calibration (%1% frames): L0(lo=%2%/%3%) L1(hi=%4%/%5%) L2(lo=%6%/%7%) L3(hi=%8%/%9%) corr13=%10%%%",
                    rx_cal_frames_,
                    rx_cal_peak_[0], rms[0],
                    rx_cal_peak_[1], rms[1],
                    rx_cal_peak_[2], rms[2],
                    rx_cal_peak_[3], rms[3],
                    corr_pct
                );
            }
        }
    }
    return true;
}
#endif

bool AudioProcessorCore::open_common(audio::PlaybackIface::EventCallback callback)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_NULL_RETURN(player_iface_, false, "Invalid player interface");
    BROOKESIA_CHECK_NULL_RETURN(recorder_iface_, false, "Invalid recorder interface");
    const auto &recorder_info = recorder_iface_->get_info();
    auto player_config = config_.playback.player;
    uint32_t target_hw_rate = recorder_info.sample_rate;
#if BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE
    decimate_48k_to_16k_ = (recorder_info.sample_rate == 16000 && recorder_info.bits == 32 && recorder_info.channels == 2);
    if (decimate_48k_to_16k_) {
        target_hw_rate = 48000;
        reset_rx_decimator();
        BROOKESIA_LOGI(
            "Hi-Fi 48k mode enabled: shared I2S 48000 Hz, AFE decimated 3:1 to 16000 Hz (core=%1%, input=%2%)",
            static_cast<const void *>(this), static_cast<const void *>(recorder_iface_.get())
        );
    }
#endif
    // Player and recorder share an I2S clock. Keep both endpoints on the coordinated hardware format.
    if ((player_config.bits != recorder_info.bits) ||
            (player_config.channels != recorder_info.channels) ||
            (player_config.sample_rate != target_hw_rate)) {
        BROOKESIA_LOGW(
            "Playback format differs from shared hardware format; using (bits=%1%, channels=%2%, rate=%3%) "
            "for shared-clock compatibility",
            recorder_info.bits, recorder_info.channels, target_hw_rate
        );
        player_config.bits = recorder_info.bits;
        player_config.channels = recorder_info.channels;
        player_config.sample_rate = target_hw_rate;
    }

    BROOKESIA_CHECK_FALSE_RETURN(player_iface_->open(player_config), false, "Failed to open audio DAC");
    lib_utils::FunctionGuard close_player_guard([this]() {
        player_iface_->close();
    });

    BROOKESIA_CHECK_FALSE_RETURN(recorder_iface_->open(), false, "Failed to open audio ADC");
    lib_utils::FunctionGuard close_recorder_guard([this]() {
        recorder_iface_->close();
    });

    auto player_write_cb = +[](uint8_t *data, int size, void *ctx) {
        auto player_iface = static_cast<audio::CodecPlayerIface *>(ctx);
        BROOKESIA_CHECK_NULL_RETURN(player_iface, ESP_FAIL, "Invalid player context");
        return player_iface->write_data(data, size) ? ESP_OK : ESP_FAIL;
    };
    auto recorder_read_cb = +[](uint8_t *data, int size, void *ctx) {
        auto self = static_cast<AudioProcessorCore *>(ctx);
        BROOKESIA_CHECK_NULL_RETURN(self, ESP_FAIL, "Invalid processor context");
        BROOKESIA_CHECK_NULL_RETURN(self->recorder_iface_, ESP_FAIL, "Invalid recorder interface");

        bool result = false;
#if BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE
        if (self->decimate_48k_to_16k_) {
            result = self->read_and_decimate_48k_to_16k(data, static_cast<size_t>(size));
        } else {
            result = self->recorder_iface_->read_data(data, size);
        }
#else
        result = self->recorder_iface_->read_data(data, size);
#endif
#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
        if (result) {
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT && BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE
            // Keep WakeNet far-field sensitivity crisp:
            // 1) 1st-order ~100 Hz high-pass strips DC bias & low-frequency enclosure/speaker rumble;
            // 2) 4x digital pre-gain with smooth soft knee above +/-16000 lifts soft speech into
            //    WakeNet9's optimal dynamic range without clipping close speech or low music.
            if (self->decimate_48k_to_16k_ && self->config_.afe.wakenet.has_value()) {
                const auto mic = self->recorder_iface_->get_info().mic_layout.find('M');
                constexpr size_t kLanes = kDecimSlots * 2;
                if (mic < kLanes) {
                    auto *pcm = reinterpret_cast<int16_t *>(data);
                    const size_t frames = static_cast<size_t>(size) / (kLanes * sizeof(int16_t));
                    float hx1 = self->wake_hpf_x1_;
                    float hy1 = self->wake_hpf_y1_;
                    for (size_t i = 0; i < frames; ++i) {
                        int16_t &sample = pcm[i * kLanes + mic];
                        const float x = static_cast<float>(sample);
                        const float y = 0.961f * (hy1 + x - hx1);
                        hx1 = x;
                        hy1 = y;
                        const int v = static_cast<int>(y * 4.0f);
                        int out = v;
                        if (v > 16000) {
                            out = 16000 + (v - 16000) / 4;
                        } else if (v < -16000) {
                            out = -16000 + (v + 16000) / 4;
                        }
                        sample = static_cast<int16_t>(std::clamp<int>(out, INT16_MIN, INT16_MAX));
                    }
                    self->wake_hpf_x1_ = hx1;
                    self->wake_hpf_y1_ = hy1;
                }
            }
#endif
            self->on_recorder_input_data(data, size);
        }
#endif

        return result ? ESP_OK : ESP_FAIL;
    };

    audio_manager_config_t manager_config = {
        .play_io = {
            .audio_info = {
                .sample_rate = player_config.sample_rate,
                .sample_bits = player_config.bits,
                .channels = player_config.channels,
                .frame_duration = 0,
            },
            .read_cb = nullptr,
            .read_ctx = nullptr,
            .write_cb = player_write_cb,
            .write_ctx = player_iface_.get(),
            .drain_cb = nullptr,
            .drain_ctx = nullptr,
        },
        .rec_io = {
            .audio_info = {
                .sample_rate = recorder_info.sample_rate,
                .sample_bits = recorder_info.bits,
                .channels = recorder_info.channels,
                .frame_duration = 0,
            },
            .read_cb = recorder_read_cb,
            .read_ctx = this,
            .write_cb = nullptr,
            .write_ctx = nullptr,
            .drain_cb = nullptr,
            .drain_ctx = nullptr,
        },
        .mic_layout = {0},
    };
    const char *afe_mic_layout = recorder_info.mic_layout.c_str();
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT && BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE
    if (decimate_48k_to_16k_ && config_.afe.wakenet.has_value() && recorder_info.mic_layout == "NMNR") {
        // Lane 3 carries the second ear microphone, not a DAC reference.
        // Use single-mic layout "NMNN" (0 ref channels) so AFE skips AEC cleanly without
        // self-cancelling voice or wasting CPU/PSRAM on a missing loopback signal.
        afe_mic_layout = "NMNN";
        BROOKESIA_LOGI("Wake AFE uses clean single-mic layout (NMNN, lane 1)");
    }
#endif
    if (*afe_mic_layout) {
        std::strncpy(
            manager_config.mic_layout, afe_mic_layout, sizeof(manager_config.mic_layout) - 1
        );
        manager_config.mic_layout[sizeof(manager_config.mic_layout) - 1] = '\0';
    }
    BROOKESIA_CHECK_ESP_ERR_RETURN(audio_manager_init(&manager_config), false, "Failed to initialize audio manager");
    lib_utils::FunctionGuard manager_guard([]() {
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(audio_manager_deinit(), {}, {
            BROOKESIA_LOGE("Failed to deinitialize audio manager");
        });
    });

    auto playback_event_cb = +[](audio_play_state_t state, void *ctx) {
        auto self = static_cast<AudioProcessorCore *>(ctx);
        BROOKESIA_CHECK_NULL_EXIT(self, "Invalid processor context");
        self->on_playback_event(static_cast<uint8_t>(state));
    };
    auto playback_config = AudioProcessorTypeConverter::convert(
                               config_.playback, reinterpret_cast<const void *>(playback_event_cb), this
                           );
    BROOKESIA_CHECK_ESP_ERR_RETURN(
        audio_playback_open(&playback_config, reinterpret_cast<audio_playback_handle_t *>(&playback_handle_)),
        false, "Failed to open playback"
    );

    {
        std::lock_guard callback_lock(playback_callback_mutex_);
        playback_callback_ = std::move(callback);
    }
    is_opened_ = true;

    manager_guard.release();
    close_player_guard.release();
    close_recorder_guard.release();

    return true;
}

void AudioProcessorCore::close_common()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_opened_) {
        return;
    }

    {
        std::lock_guard callback_lock(playback_callback_mutex_);
        playback_callback_ = nullptr;
    }
    if (playback_handle_ != nullptr) {
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(
        audio_playback_close(AudioProcessorTypeConverter::to_playback_handle(playback_handle_)), {}, {
            BROOKESIA_LOGE("Failed to close playback");
        }
        );
        playback_handle_ = nullptr;
    }

    BROOKESIA_CHECK_ESP_ERR_EXECUTE(audio_manager_deinit(), {}, {
        BROOKESIA_LOGE("Failed to deinitialize audio manager");
    });

    if (player_iface_) {
        player_iface_->close();
    }
    if (recorder_iface_) {
        recorder_iface_->close();
    }

    is_opened_ = false;
}

bool AudioProcessorCore::open_voice_capture()
{
    if (voice_capture_active_.exchange(true)) return false;
    if (acquire()) return true;
    voice_capture_active_.store(false);
    return false;
}

void AudioProcessorCore::close_voice_capture()
{
    if (voice_capture_active_.exchange(false)) release();
}

bool AudioProcessorCore::read_voice_pcm(int16_t *samples, size_t count, int16_t *reference)
{
#if BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE && BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
    std::lock_guard lock(mutex_);
    if (!voice_capture_active_ || !is_opened_ || is_encoder_started_ || !decimate_48k_to_16k_ ||
            !samples || count > 320) return false;
    const auto &layout = recorder_iface_->get_info().mic_layout;
    constexpr size_t kLanesPerFrame = kDecimSlots * 2; // 4 x int16 lanes packed in 2 x int32 I2S slots
    const auto mic_lane = layout.find('M');
    const auto ref_lane = layout.find('R');
    if (mic_lane >= kLanesPerFrame || (reference && ref_lane >= kLanesPerFrame)) return false;
    int32_t pcm[320 * kDecimSlots];
    if (!read_and_decimate_48k_to_16k(reinterpret_cast<uint8_t *>(pcm), count * kDecimSlots * sizeof(int32_t))) return false;
    const auto *lanes = reinterpret_cast<const int16_t *>(pcm);
    for (size_t i = 0; i < count; ++i) {
        if (reference) reference[i] = lanes[i * kLanesPerFrame + ref_lane];
        samples[i] = lanes[i * kLanesPerFrame + mic_lane];
    }
    return true;
#else
    (void)samples;
    (void)count;
    (void)reference;
    return false;
#endif
}

bool AudioProcessorCore::play(const std::string &url)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(is_opened_, false, "Audio processor core is not opened");
    auto ret = audio_playback_play(AudioProcessorTypeConverter::to_playback_handle(playback_handle_), url.c_str());
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to play URL: %1%", url);
    player_iface_->set_playback_silenced(false);

    return true;
}

bool AudioProcessorCore::pause()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(is_opened_, false, "Audio processor core is not opened");
    auto ret = audio_playback_pause(AudioProcessorTypeConverter::to_playback_handle(playback_handle_));
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to pause playback");
    player_iface_->set_playback_silenced(true);

    return true;
}

bool AudioProcessorCore::resume()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(is_opened_, false, "Audio processor core is not opened");
    auto ret = audio_playback_resume(AudioProcessorTypeConverter::to_playback_handle(playback_handle_));
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to resume playback");
    player_iface_->set_playback_silenced(false);

    return true;
}

bool AudioProcessorCore::stop()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(is_opened_, false, "Audio processor core is not opened");
    auto ret = audio_playback_stop(AudioProcessorTypeConverter::to_playback_handle(playback_handle_));
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to stop playback");

    return true;
}

bool AudioProcessorCore::seek(uint64_t byte_pos)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(is_opened_, false, "Audio processor core is not opened");
    auto ret = audio_playback_seek(AudioProcessorTypeConverter::to_playback_handle(playback_handle_), byte_pos);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to seek playback to %1%", byte_pos);

    return true;
}

uint64_t AudioProcessorCore::get_stream_size() const
{
    if (!is_opened_ || playback_handle_ == nullptr) {
        return 0;
    }
    return audio_playback_get_stream_size(AudioProcessorTypeConverter::to_playback_handle(playback_handle_));
}

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
std::vector<std::string> AudioProcessorCore::get_afe_wake_words()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    const auto &afe_config = config_.afe;
    if (!afe_config.wakenet.has_value()) {
        return {};
    }

    auto partition_label = afe_config.wakenet.value().model_partition_label;
    if (partition_label.empty()) {
        return {};
    }

    std::vector<std::string> wake_words_array;
    auto get_wake_words = [&wake_words_array, partition_label]() {
        auto models = esp_srmodel_init(partition_label.c_str());
        BROOKESIA_CHECK_NULL_EXIT(models, "Failed to get models");

        for (size_t i = 0; i < models->num; i++) {
            auto wake_words_str = esp_srmodel_get_wake_words(models, models->model_name[i]);
            if (!wake_words_str) {
                BROOKESIA_LOGE("Failed to get wake words for model: %1%", models->model_name[i]);
                continue;
            }

            std::string wake_words(wake_words_str);
            free(wake_words_str);

            size_t pos = 0;
            while ((pos = wake_words.find(';')) != std::string::npos) {
                std::string wake_word = wake_words.substr(0, pos);
                wake_word.erase(0, wake_word.find_first_not_of(" \t"));
                wake_word.erase(wake_word.find_last_not_of(" \t") + 1);
                if (!wake_word.empty()) {
                    wake_words_array.push_back(wake_word);
                }
                wake_words.erase(0, pos + 1);
            }
            wake_words.erase(0, wake_words.find_first_not_of(" \t"));
            wake_words.erase(wake_words.find_last_not_of(" \t") + 1);
            if (!wake_words.empty()) {
                wake_words_array.push_back(wake_words);
            }
        }
    };

    if (lib_utils::ThreadConfig::check_stack_cache_safe() || (get_static_srmodels() != nullptr)) {
        get_wake_words();
    } else {
        BROOKESIA_THREAD_CONFIG_GUARD({
            .stack_size = GET_WAKE_WORDS_THREAD_STACK_SIZE,
            .stack_in_ext = false,
        });
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            boost::thread(get_wake_words).join(), std::vector<std::string>(), "Failed to get wake words in new thread"
        );
    }

    return wake_words_array;
}

bool AudioProcessorCore::start_encoder(
    const audio::EncoderDynamicConfig &dynamic_config, audio::EncoderIface::Callbacks callbacks
)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    std::lock_guard recorder_lock(recorder_mutex_);

    if (is_encoder_started()) {
        BROOKESIA_LOGD("Encoder is already running");
        return true;
    }

    if (recorder_parked_) {
        auto parked = AudioProcessorTypeConverter::to_recorder_handle(recorder_handle_);
        if (recorder_config_ == dynamic_config) {
            if (audio_recorder_resume(parked) != ESP_OK) {
                BROOKESIA_LOGE("Failed to resume parked recorder");
                return false;
            }
            {
                std::lock_guard lock(mutex_);
                encoder_callbacks_ = std::move(callbacks);
            }
            recorder_parked_ = false;
            is_encoder_started_ = true;
            if (recorder_config_.enable_afe) {
                set_recorder_afe_suspended(parked, false, config_.afe.wakenet.has_value());
                if (config_.afe.wakenet.has_value()) {
                    apply_recorder_wakenet_sensitivity(parked);
                }
            }
            BROOKESIA_LOGI("Resumed recorder after raw voice capture");
            return true;
        }
        BROOKESIA_CHECK_FALSE_RETURN(audio_recorder_close_wrapper(parked), false, "Failed to close parked recorder");
        recorder_handle_ = nullptr;
        recorder_parked_ = false;
        recorder_alive_.store(false, std::memory_order_release);
        release();
    }

    BROOKESIA_CHECK_FALSE_RETURN(acquire(), false, "Failed to acquire audio processor core");
    lib_utils::FunctionGuard release_guard([this]() {
        release();
    });

    auto event_cb = +[](audio_recorder_handle_t recorder, void *event, void *ctx) {
        (void)recorder;
        auto self = static_cast<AudioProcessorCore *>(ctx);
        BROOKESIA_CHECK_NULL_EXIT(self, "Invalid processor context");
        self->on_recorder_event(event);
    };
    const auto afe_config = dynamic_config.enable_afe ? config_.afe : AudioProcessorAFE_Config{};
    auto recorder_config = AudioProcessorTypeConverter::convert(
                               config_.encoder, dynamic_config, afe_config, afe_model_partition_label_,
                               afe_mn_language_, reinterpret_cast<const void *>(event_cb), this
                           );
    auto *recorder_handle_ptr = reinterpret_cast<audio_recorder_handle_t *>(&recorder_handle_);

    BROOKESIA_CHECK_FALSE_RETURN(
        audio_recorder_open_wrapper(&recorder_config, recorder_handle_ptr), false, "Failed to open recorder"
    );
    auto recorder_handle = AudioProcessorTypeConverter::to_recorder_handle(recorder_handle_);
    lib_utils::FunctionGuard close_recorder_guard([recorder_handle]() {
        BROOKESIA_CHECK_FALSE_EXECUTE(audio_recorder_close_wrapper(recorder_handle), {}, {
            BROOKESIA_LOGE("Failed to close recorder");
        });
    });

    {
        std::lock_guard lock(mutex_);
        encoder_callbacks_ = std::move(callbacks);
    }
    recorder_config_ = dynamic_config;

    close_recorder_guard.release();
    release_guard.release();
    recorder_alive_.store(true, std::memory_order_release);
    is_encoder_started_ = true;
    is_encoder_paused_ = false;
    if (dynamic_config.enable_afe && config_.afe.wakenet.has_value()) {
        apply_recorder_wakenet_sensitivity(recorder_handle);
    }

    return true;
}

int AudioProcessorCore::read_encoded_data(uint8_t *data, size_t size)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    std::lock_guard recorder_lock(recorder_mutex_);

    BROOKESIA_CHECK_NULL_RETURN(data, -1, "Invalid encoder data buffer");
    if (size == 0 || !is_encoder_started() || is_encoder_paused()) {
        return 0;
    }

    auto recorder_handle = AudioProcessorTypeConverter::to_recorder_handle(recorder_handle_);
    BROOKESIA_CHECK_NULL_RETURN(recorder_handle, -1, "Invalid recorder handle");

    return audio_recorder_try_read_data(recorder_handle, data, size);
}

void AudioProcessorCore::stop_encoder()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    std::lock_guard recorder_lock(recorder_mutex_);

    if (!recorder_handle_) {
        return;
    }

    auto recorder_handle = AudioProcessorTypeConverter::to_recorder_handle(recorder_handle_);
    // The model and recorder task can survive an intercom without holding the ADC.
    if (is_encoder_started() && voice_capture_active_ && audio_recorder_pause(recorder_handle) == ESP_OK) {
        if (recorder_config_.enable_afe) set_recorder_afe_suspended(recorder_handle, true);
        {
            std::lock_guard lock(mutex_);
            encoder_callbacks_ = {};
        }
        recorder_parked_ = true;
        is_encoder_started_ = false;
        is_encoder_paused_ = false;
        BROOKESIA_LOGI("Parked recorder for raw voice capture");
        return;
    }
    // A failed close can leave the old recorder running. Keep its ownership intact.
    BROOKESIA_CHECK_FALSE_EXIT(audio_recorder_close_wrapper(recorder_handle), "Failed to close recorder");
    recorder_handle_ = nullptr;
    recorder_parked_ = false;
    recorder_alive_.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mutex_);
        encoder_callbacks_ = {};
    }
    is_encoder_started_ = false;
    is_encoder_paused_ = false;
    release();
}

bool AudioProcessorCore::force_close_recorder()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    std::lock_guard recorder_lock(recorder_mutex_);
    if (!recorder_handle_) {
        recorder_parked_ = false;
        recorder_alive_.store(false, std::memory_order_release);
        return true;
    }
    auto recorder_handle = AudioProcessorTypeConverter::to_recorder_handle(recorder_handle_);
    BROOKESIA_CHECK_FALSE_RETURN(audio_recorder_close_wrapper(recorder_handle), false, "Failed to force-close recorder");
    recorder_handle_ = nullptr;
    recorder_parked_ = false;
    recorder_alive_.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mutex_);
        encoder_callbacks_ = {};
    }
    is_encoder_started_ = false;
    is_encoder_paused_ = false;
    release();
    BROOKESIA_LOGI("Force-closed audio recorder handle");
    return true;
}

void AudioProcessorCore::pause_encoder()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    is_encoder_paused_ = true;
}

void AudioProcessorCore::resume_encoder()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    is_encoder_paused_ = false;
}

void AudioProcessorCore::set_wakenet_sensitivity_default(int level)
{
    s_wakenet_sensitivity.store(std::clamp(level, 0, 2), std::memory_order_release);
}

void AudioProcessorCore::apply_wakenet_sensitivity()
{
    std::lock_guard recorder_lock(recorder_mutex_);
    if (!recorder_handle_ || !is_encoder_started_ || recorder_parked_ ||
            !recorder_config_.enable_afe || !config_.afe.wakenet.has_value()) {
        return;
    }
    apply_recorder_wakenet_sensitivity(AudioProcessorTypeConverter::to_recorder_handle(recorder_handle_));
}

void AudioProcessorCore::reset_afe_wakeup(bool flush_buffer)
{
    std::lock_guard recorder_lock(recorder_mutex_);
    if (!recorder_handle_ || !is_encoder_started_ || recorder_parked_ || !recorder_config_.enable_afe) {
        return;
    }
    auto rec = AudioProcessorTypeConverter::to_recorder_handle(recorder_handle_);
    esp_gmf_element_handle_t afe_el = nullptr;
    if (audio_recorder_get_afe_element_handle(rec, &afe_el) == ESP_OK && afe_el != nullptr) {
        (void)esp_gmf_afe_trigger_sleep(afe_el);
    }
    esp_gmf_afe_manager_handle_t afe_mgr = nullptr;
    if (audio_recorder_get_afe_manager_handle(rec, &afe_mgr) == ESP_OK && afe_mgr != nullptr) {
        if (config_.afe.wakenet.has_value()) {
            (void)esp_gmf_afe_manager_enable_features(afe_mgr, ESP_AFE_FEATURE_WAKENET, true);
        }
        if (flush_buffer) {
            (void)esp_gmf_afe_manager_reset_buffer(afe_mgr);
        }
    }
    BROOKESIA_LOGI("AFE wakeup reset (flush=%1%)", flush_buffer ? 1 : 0);
}

bool AudioProcessorCore::start_decoder(const audio::DecoderDynamicConfig &dynamic_config)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (is_decoder_started()) {
        BROOKESIA_LOGD("Decoder is already running");
        return true;
    }

    BROOKESIA_CHECK_FALSE_RETURN(acquire(), false, "Failed to acquire audio processor core");
    lib_utils::FunctionGuard release_guard([this]() {
        release();
    });

    auto feeder_config = AudioProcessorTypeConverter::convert(config_.decoder, dynamic_config);
    BROOKESIA_CHECK_ESP_ERR_RETURN(
        audio_feeder_open(&feeder_config, reinterpret_cast<audio_feeder_handle_t *>(&feeder_handle_)), false,
        "Failed to open feeder"
    );
    auto feeder_handle = AudioProcessorTypeConverter::to_feeder_handle(feeder_handle_);
    lib_utils::FunctionGuard close_feeder_guard([feeder_handle]() {
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(audio_feeder_close(feeder_handle), {}, {
            BROOKESIA_LOGE("Failed to close feeder");
        });
    });

    auto playback_handle = AudioProcessorTypeConverter::to_playback_handle(playback_handle_);
    BROOKESIA_CHECK_ESP_ERR_RETURN(
        audio_processor_mixer_open(playback_handle, feeder_handle), false, "Failed to open mixer"
    );
    lib_utils::FunctionGuard close_mixer_guard([]() {
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(audio_processor_mixer_close(), {}, {
            BROOKESIA_LOGE("Failed to close mixer");
        });
    });

    BROOKESIA_CHECK_ESP_ERR_RETURN(audio_feeder_start(feeder_handle), false, "Failed to start feeder");

    close_feeder_guard.release();
    close_mixer_guard.release();
    release_guard.release();
    is_decoder_started_ = true;

    return true;
}

void AudioProcessorCore::stop_decoder()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_decoder_started()) {
        return;
    }

    BROOKESIA_CHECK_ESP_ERR_EXECUTE(
    audio_feeder_close(AudioProcessorTypeConverter::to_feeder_handle(feeder_handle_)), {}, {
        BROOKESIA_LOGE("Failed to close feeder");
    }
    );
    feeder_handle_ = nullptr;
    BROOKESIA_CHECK_ESP_ERR_EXECUTE(audio_processor_mixer_close(), {}, {
        BROOKESIA_LOGE("Failed to close mixer");
    });
    is_decoder_started_ = false;
    release();
}

bool AudioProcessorCore::feed_decoder_data(const uint8_t *data, size_t size)
{
    BROOKESIA_CHECK_FALSE_RETURN(is_decoder_started_, false, "Decoder is not running");
    BROOKESIA_CHECK_NULL_RETURN(data, false, "Invalid decoder data");

    auto feeder_handle = AudioProcessorTypeConverter::to_feeder_handle(feeder_handle_);
    if (size != 0) player_iface_->set_playback_silenced(false);
    auto result = audio_feeder_feed_data(feeder_handle, const_cast<uint8_t *>(data), size);
    BROOKESIA_CHECK_ESP_ERR_RETURN(result, false, "Failed to feed decoder data");

    return true;
}
#endif

void AudioProcessorCore::on_playback_event(uint8_t state)
{
    audio::PlayState new_state = audio::PlayState::Idle;
    switch (static_cast<audio_play_state_t>(state)) {
    case AUDIO_PLAY_STATE_IDLE:
    case AUDIO_PLAY_STATE_FINISHED:
    case AUDIO_PLAY_STATE_STOPPED:
        new_state = audio::PlayState::Idle;
        break;
    case AUDIO_PLAY_STATE_PLAYING:
        new_state = audio::PlayState::Playing;
        break;
    case AUDIO_PLAY_STATE_PAUSED:
        new_state = audio::PlayState::Paused;
        break;
    case AUDIO_PLAY_STATE_ERROR:
        new_state = audio::PlayState::Error;
        break;
    default:
        BROOKESIA_LOGE("Invalid playback state: %1%", state);
        return;
    }

    audio::PlaybackIface::EventCallback callback;
    {
        std::lock_guard lock(playback_callback_mutex_);
        callback = playback_callback_;
        if (callback) {
            ++playback_callbacks_in_flight_;
        }
    }
    if (callback) {
        PlaybackCallbackFrame frame{this, playback_callback_frame_};
        playback_callback_frame_ = &frame;
        lib_utils::FunctionGuard callback_guard([this, &frame]() {
            playback_callback_frame_ = frame.previous;
            std::lock_guard lock(playback_callback_mutex_);
            if (--playback_callbacks_in_flight_ == 0) {
                playback_callback_condition_.notify_all();
            }
        });
        callback(new_state);
    }
}

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
void AudioProcessorCore::on_recorder_event(void *event)
{
    auto afe_evt = static_cast<esp_gmf_afe_evt_t *>(event);
    BROOKESIA_CHECK_NULL_EXIT(afe_evt, "AFE event is null");

    switch (afe_evt->type) {
    case ESP_GMF_AFE_EVT_WAKEUP_START:
        if (afe_evt->event_data && afe_evt->data_len >= sizeof(esp_gmf_afe_wakeup_info_t)) {
            const auto *info = static_cast<const esp_gmf_afe_wakeup_info_t *>(afe_evt->event_data);
            BROOKESIA_LOGI("AFE WakeStart: word=%1% model=%2% vol=%3% dBFS",
                           info->wake_word_index, info->wakenet_model_index, info->data_volume);
        }
        emit_afe_event(audio::AfeEvent::WakeStart);
        break;
    case ESP_GMF_AFE_EVT_VAD_START:
        emit_afe_event(audio::AfeEvent::VAD_Start);
        break;
    case ESP_GMF_AFE_EVT_VAD_END:
        emit_afe_event(audio::AfeEvent::VAD_End);
        break;
    case ESP_GMF_AFE_EVT_VCMD_DECTECTED:
#if BROOKESIA_HAL_ADAPTOR_AUDIO_PROCESSOR_AFE_USE_CUSTOM
        emit_afe_event(audio::AfeEvent::WakeStart);
#endif
        break;
    case ESP_GMF_AFE_EVT_VCMD_DECT_TIMEOUT:
    default:
        BROOKESIA_LOGD("Unsupported AFE event: %1%", afe_evt->type);
        break;
    }
}

void AudioProcessorCore::on_recorder_input_data(const uint8_t *data, size_t size)
{
    audio::EncoderIface::DataCallback callback;
    {
        std::lock_guard lock(mutex_);
        callback = encoder_callbacks_.recorder_data;
    }
    if (callback) {
        callback(data, size);
    }
}

void AudioProcessorCore::emit_afe_event(audio::AfeEvent event)
{
    audio::EncoderIface::AfeEventCallback callback;
    {
        std::lock_guard lock(mutex_);
        callback = encoder_callbacks_.afe_event;
    }
    if (callback) {
        callback(event);
    }
}
#endif

AudioPlaybackImpl::AudioPlaybackImpl(std::shared_ptr<AudioProcessorCore> core)
    : core_(std::move(core))
{
}

AudioPlaybackImpl::~AudioPlaybackImpl()
{
    close();
}

bool AudioPlaybackImpl::open(EventCallback callback)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    auto lifecycle = lifecycle_;
    auto core = core_;
    {
        boost::lock_guard lock(lifecycle->mutex);
        if (lifecycle->opened) {
            return true;
        }
        if (lifecycle->opening || lifecycle->closing || lifecycle->worker_active) {
            return false;
        }
        lifecycle->opening = true;
        lifecycle->worker_active = true;
    }
    try {
        BROOKESIA_THREAD_CONFIG_GUARD({
            .name = "AudioClose",
            .stack_size = PLAYBACK_CLOSE_THREAD_STACK_SIZE,
            .stack_in_ext = true,
        });
        boost::thread(&AudioPlaybackImpl::run_close_worker, lifecycle, core).detach();
    } catch (const std::exception &error) {
        boost::lock_guard lock(lifecycle->mutex);
        lifecycle->opening = false;
        lifecycle->closing = false;
        lifecycle->worker_active = false;
        lifecycle->condition.notify_all();
        BROOKESIA_LOGE("Failed to start playback cleanup worker: %1%", error.what());
        return false;
    }
    bool acquired = false;
    try {
        acquired = core && core->acquire(std::move(callback));
    } catch (...) {
        boost::lock_guard lock(lifecycle->mutex);
        lifecycle->opening = false;
        lifecycle->condition.notify_all();
        throw;
    }
    boost::unique_lock lock(lifecycle->mutex);
    lifecycle->opening = false;
    lifecycle->acquired = acquired;
    lifecycle->opened = acquired && !lifecycle->closing;
    lifecycle->condition.notify_all();
    if (!acquired) {
        lifecycle->condition.wait(lock, [&]() {
            return !lifecycle->worker_active;
        });
    }
    return lifecycle->opened;
}

void AudioPlaybackImpl::run_close_worker(
    std::shared_ptr<Lifecycle> lifecycle, std::shared_ptr<AudioProcessorCore> core
)
{
    bool acquired = false;
    {
        boost::unique_lock lock(lifecycle->mutex);
        lifecycle->condition.wait(lock, [&]() {
            return !lifecycle->opening && (lifecycle->closing || !lifecycle->acquired);
        });
        acquired = lifecycle->acquired;
    }
    auto *previous_close = active_close_lifecycle_;
    active_close_lifecycle_ = lifecycle.get();
    lib_utils::FunctionGuard close_guard([previous_close]() {
        active_close_lifecycle_ = previous_close;
    });
    if (core && acquired) {
        core->clear_playback_callback();
        core->release();
    }
    boost::lock_guard lock(lifecycle->mutex);
    lifecycle->acquired = false;
    lifecycle->closing = false;
    lifecycle->worker_active = false;
    lifecycle->condition.notify_all();
}

void AudioPlaybackImpl::close()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    auto lifecycle = lifecycle_;
    auto core = core_;
    const bool from_callback = core && core->inside_playback_callback();
    {
        boost::unique_lock lock(lifecycle->mutex);
        if (lifecycle->closing) {
            if (from_callback || active_close_lifecycle_ == lifecycle.get()) {
                return;
            }
            lifecycle->condition.wait(lock, [&]() {
                return !lifecycle->closing;
            });
            return;
        }
        if (!lifecycle->opened && !lifecycle->opening) {
            return;
        }
        lifecycle->closing = true;
        lifecycle->opened = false;
        lifecycle->condition.notify_all();
    }
    if (from_callback) {
        // The SDK closes by waiting for its event task; let the worker drain it.
        core->disable_playback_callback();
        return;
    }
    boost::unique_lock lock(lifecycle->mutex);
    lifecycle->condition.wait(lock, [&]() {
        return !lifecycle->closing;
    });
}

bool AudioPlaybackImpl::play(const std::string &url)
{
    BROOKESIA_CHECK_FALSE_RETURN(is_opened(), false, "Audio playback is not opened");
    return core_->play(url);
}

bool AudioPlaybackImpl::pause()
{
    BROOKESIA_CHECK_FALSE_RETURN(is_opened(), false, "Audio playback is not opened");
    return core_->pause();
}

bool AudioPlaybackImpl::resume()
{
    BROOKESIA_CHECK_FALSE_RETURN(is_opened(), false, "Audio playback is not opened");
    return core_->resume();
}

bool AudioPlaybackImpl::stop()
{
    BROOKESIA_CHECK_FALSE_RETURN(is_opened(), false, "Audio playback is not opened");
    return core_->stop();
}

bool AudioPlaybackImpl::seek(uint64_t byte_pos)
{
    BROOKESIA_CHECK_FALSE_RETURN(is_opened(), false, "Audio playback is not opened");
    return core_->seek(byte_pos);
}

uint64_t AudioPlaybackImpl::get_stream_size() const
{
    if (!is_opened()) {
        return 0;
    }
    return core_->get_stream_size();
}

#if BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_RECORDING_IMPL
AudioEncoderImpl::AudioEncoderImpl(std::shared_ptr<AudioProcessorCore> core)
    : core_(std::move(core))
{
}

AudioEncoderImpl::~AudioEncoderImpl()
{
    stop();
}

std::vector<std::string> AudioEncoderImpl::get_afe_wake_words()
{
    BROOKESIA_CHECK_NULL_RETURN(core_, std::vector<std::string>(), "Invalid audio processor core");
    return core_->get_afe_wake_words();
}

bool AudioEncoderImpl::start(const audio::EncoderDynamicConfig &config, Callbacks callbacks)
{
    BROOKESIA_CHECK_NULL_RETURN(core_, false, "Invalid audio processor core");
    return core_->start_encoder(config, std::move(callbacks));
}

int AudioEncoderImpl::read_encoded_data(uint8_t *data, size_t size)
{
    BROOKESIA_CHECK_NULL_RETURN(core_, -1, "Invalid audio processor core");
    return core_->read_encoded_data(data, size);
}

void AudioEncoderImpl::stop()
{
    if (core_) {
        core_->stop_encoder();
    }
}

void AudioEncoderImpl::pause()
{
    if (core_) {
        core_->pause_encoder();
    }
}

void AudioEncoderImpl::resume()
{
    if (core_) {
        core_->resume_encoder();
    }
}

bool AudioEncoderImpl::is_started() const
{
    return core_ && core_->is_encoder_started();
}

bool AudioEncoderImpl::is_paused() const
{
    return core_ && core_->is_encoder_paused();
}

AudioDecoderImpl::AudioDecoderImpl(std::shared_ptr<AudioProcessorCore> core)
    : core_(std::move(core))
{
}

AudioDecoderImpl::~AudioDecoderImpl()
{
    stop();
}

bool AudioDecoderImpl::start(const audio::DecoderDynamicConfig &config)
{
    BROOKESIA_CHECK_NULL_RETURN(core_, false, "Invalid audio processor core");
    return core_->start_decoder(config);
}

void AudioDecoderImpl::stop()
{
    if (core_) {
        core_->stop_decoder();
    }
}

bool AudioDecoderImpl::is_started() const
{
    return core_ && core_->is_decoder_started();
}

bool AudioDecoderImpl::feed_data(const uint8_t *data, size_t size)
{
    BROOKESIA_CHECK_NULL_RETURN(core_, false, "Invalid audio processor core");
    return core_->feed_decoder_data(data, size);
}
#endif

} // namespace esp_brookesia::hal
#endif // BROOKESIA_HAL_ADAPTOR_AUDIO_ENABLE_PROCESSOR_IMPL
