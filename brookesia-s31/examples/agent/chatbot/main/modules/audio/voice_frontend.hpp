#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "brookesia/hal_adaptor/audio/device.hpp"
#include "esp_aec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ns.h"

namespace watch_audio {

// HAL arbitrates microphone reads, but not the interval between closing the
// recorder and restoring XiaoZhi. Only the session owner may suspend/resume it.
inline std::mutex voice_session_mutex;

/*
 * Shared 16 kHz mono voice capture & enhancement pipeline for:
 *   - Monitor listening / Monitor two-way talk / Voice call / Video call (Core 1: HPF + AEC + NS + AGC)
 *   - Camera MP4 microphone recording (Core 0: HPF + NS + AGC, no PIE-SIMD AEC)
 *
 * Uses ES8389 hardware ADCL (mic) + DACR (speaker reference) via AudioDevice::read_voice_pcm().
 */
class VoiceFrontEnd {
public:
    static constexpr size_t kFrameSamples = 320; // 20 ms @ 16 kHz
    static constexpr size_t kSubframeSamples = 160; // 10 ms @ 16 kHz (NS Pro frame size)
    using Frame = std::array<int16_t, kFrameSamples>;

    struct Options {
        bool enable_aec = true; // Must run on Core 1 on ESP32-S31 (PIE SIMD)
        bool enable_ns = true;
        bool enable_agc = true;
        int ns_mode = 1;        // 0=Mild, 1=Medium, 2=Aggressive
        float target_duck = 1.0f; // Far-end downlink echo ducking multiplier (1.0=normal, e.g. 0.14 while speaker active)
        const char *log_tag = "VoiceFE";
    };

    ~VoiceFrontEnd() { close(); }

    bool open()
    {
        if (!opened_) {
            opened_ = esp_brookesia::hal::AudioDevice::get_instance().open_voice_capture();
        }
        return opened_;
    }

    void close()
    {
        if (aec_) {
            aec_destroy(aec_);
            aec_ = nullptr;
        }
        if (ns_) {
            ns_destroy(ns_);
            ns_ = nullptr;
        }
        heap_caps_free(storage_);
        storage_ = nullptr;
        chunk_ = offset_ = 0;
        hpf_mic_x1_ = hpf_mic_y1_ = 0.0f;
        hpf_ref_x1_ = hpf_ref_y1_ = 0.0f;
        agc_gain_ = 1.0f;
        duck_gain_ = 1.0f;
        frames_processed_ = 0;
        if (opened_) {
            esp_brookesia::hal::AudioDevice::get_instance().close_voice_capture();
            opened_ = false;
        }
    }

    bool is_open() const { return opened_; }

    bool read(Frame &frame, const Options &opt)
    {
        auto &device = esp_brookesia::hal::AudioDevice::get_instance();
        int raw_mic_peak = 0;
        int raw_ref_peak = 0;
        int aec_out_peak = 0;

        if (!opt.enable_aec) {
            offset_ = chunk_;
            if (!device.read_voice_pcm(frame.data(), frame.size())) {
                return false;
            }
            for (int16_t &s : frame) {
                raw_mic_peak = std::max(raw_mic_peak, std::abs(static_cast<int>(s)));
                s = highpass_step(s, hpf_mic_x1_, hpf_mic_y1_);
            }
            aec_out_peak = raw_mic_peak;
        } else {
            if (!ensure_aec()) {
                return false;
            }
            auto *ref = storage_ + chunk_;
            auto *clean = ref + chunk_;
            for (size_t pos = 0; pos < frame.size();) {
                if (offset_ == chunk_) {
                    for (size_t i = 0; i < chunk_;) {
                        const size_t n = std::min(kFrameSamples, chunk_ - i);
                        if (!device.read_voice_pcm(storage_ + i, n, ref + i)) {
                            return false;
                        }
                        i += n;
                    }
                    for (size_t i = 0; i < chunk_; ++i) {
                        raw_mic_peak = std::max(raw_mic_peak, std::abs(static_cast<int>(storage_[i])));
                        raw_ref_peak = std::max(raw_ref_peak, std::abs(static_cast<int>(ref[i])));
                        storage_[i] = highpass_step(storage_[i], hpf_mic_x1_, hpf_mic_y1_);
                        ref[i] = highpass_step(ref[i], hpf_ref_x1_, hpf_ref_y1_);
                    }
                    aec_process(aec_, storage_, ref, clean);
                    for (size_t i = 0; i < chunk_; ++i) {
                        aec_out_peak = std::max(aec_out_peak, std::abs(static_cast<int>(clean[i])));
                    }
                    offset_ = 0;
                }
                const size_t n = std::min(frame.size() - pos, chunk_ - offset_);
                std::copy_n(clean + offset_, n, frame.data() + pos);
                offset_ += n;
                pos += n;
            }
        }

        // Stage 2: WebRTC Noise Suppression Pro (two 10 ms = 160-sample subframes)
        if (opt.enable_ns) {
            if (!ns_) {
                ns_ = ns_pro_create(10, std::clamp(opt.ns_mode, 0, 2), 16000);
            }
            if (ns_) {
                int16_t tmp[kSubframeSamples];
                ns_process(ns_, frame.data(), tmp);
                std::copy_n(tmp, kSubframeSamples, frame.data());
                ns_process(ns_, frame.data() + kSubframeSamples, tmp);
                std::copy_n(tmp, kSubframeSamples, frame.data() + kSubframeSamples);
            }
        }

        // Stage 3: Noise-gated smooth RMS AGC + far-end echo ducking + soft-knee peak limiter
        const float want_duck = std::clamp(opt.target_duck, 0.08f, 1.0f);
        const float duck_alpha = (want_duck < duck_gain_) ? 0.55f : 0.14f; // fast duck on speaker start, smooth release
        duck_gain_ += (want_duck - duck_gain_) * duck_alpha;

        int final_peak = 0;
        if (opt.enable_agc) {
            int64_t sum_sq = 0;
            for (int16_t s : frame) {
                sum_sq += static_cast<int64_t>(s) * s;
            }
            const float rms = std::sqrt(static_cast<float>(sum_sq) / static_cast<float>(kFrameSamples));
            float target_gain = agc_gain_;
            if (want_duck < 0.9f) {
                // Hold AGC steady while speaker downlink is active so we don't amplify speaker bleed
                agc_gain_ += (1.0f - agc_gain_) * 0.05f;
            } else if (rms > 180.0f) {
                // Active voice: aim for ~4600 RMS (-17 dBFS avg, crisp & comfortable), clamped [0.5x..3.2x]
                target_gain = std::clamp(4600.0f / rms, 0.50f, 3.20f);
                const float alpha = (target_gain < agc_gain_) ? 0.35f : 0.08f; // fast attack, smooth release
                agc_gain_ += (target_gain - agc_gain_) * alpha;
            } else {
                // Silence / noise floor: gently relax back toward unity so room noise never pumps up
                agc_gain_ += (1.0f - agc_gain_) * 0.03f;
            }
            const float eff_gain = agc_gain_ * duck_gain_;
            for (int16_t &s : frame) {
                float v = static_cast<float>(s) * eff_gain;
                // Soft-knee limiter above 24000 -> smoothly saturates below 30500
                const float av = std::fabs(v);
                if (av > 24000.0f) {
                    const float excess = av - 24000.0f;
                    const float limited = 24000.0f + (6500.0f * excess) / (excess + 6500.0f);
                    v = (v < 0.0f) ? -limited : limited;
                }
                const int iv = std::clamp(static_cast<int>(std::lround(v)), -32767, 32767);
                s = static_cast<int16_t>(iv);
                final_peak = std::max(final_peak, std::abs(iv));
            }
        } else {
            for (int16_t &s : frame) {
                const int iv = std::clamp(static_cast<int>(std::lround(static_cast<float>(s) * duck_gain_)), -32767, 32767);
                s = static_cast<int16_t>(iv);
                final_peak = std::max(final_peak, std::abs(iv));
            }
        }

        if (++frames_processed_ == 1 || frames_processed_ % 250 == 0) {
            ESP_LOGI(opt.log_tag ? opt.log_tag : "VoiceFE",
                     "frames=%u aec=%d mic_pk=%d ref_pk=%d aec_pk=%d out_pk=%d gain=%.2f",
                     frames_processed_, opt.enable_aec ? 1 : 0,
                     raw_mic_peak, raw_ref_peak, aec_out_peak, final_peak, agc_gain_);
        }
        return true;
    }

private:
    static inline int16_t highpass_step(int16_t sample, float &x1, float &y1)
    {
        // 1st-order ~100 Hz high-pass @ 16 kHz (R = 0.961) removes DC bias & enclosure rumble
        const float x = static_cast<float>(sample);
        const float y = 0.961f * (y1 + x - x1);
        x1 = x;
        y1 = y;
        return static_cast<int16_t>(std::clamp(static_cast<int>(std::lround(y)), -32767, 32767));
    }

    bool ensure_aec()
    {
        if (aec_ && storage_) return true;
        aec_config_t config{};
        config.mic_num = 1;
        config.ref_num = 1;
        config.out_num = 1;
        config.filter_length = 6; // 96 ms tail for close desk/enclosure reflections
        config.sample_rate = 16000;
        config.caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        config.mode = AEC_MODE_FD_HIGH_PERF;
        config.nlp_level = AEC_NLP_LEVEL_AGGR;
        aec_ = aec_create_from_config(&config);
        if (!aec_) {
            config.mode = AEC_MODE_FD_LOW_COST;
            config.filter_length = 4;
            aec_ = aec_create_from_config(&config);
            if (!aec_) return false;
        }
        const int n = aec_get_chunksize(aec_);
        if (n <= 0 || n > 2048 || (n % 8) != 0) {
            aec_destroy(aec_);
            aec_ = nullptr;
            return false;
        }
        chunk_ = static_cast<size_t>(n);
        storage_ = static_cast<int16_t *>(heap_caps_aligned_alloc(
            16, chunk_ * 3 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!storage_) {
            aec_destroy(aec_);
            aec_ = nullptr;
            chunk_ = 0;
            return false;
        }
        offset_ = chunk_;
        return true;
    }

    aec_handle_t *aec_ = nullptr;
    ns_handle_t ns_ = nullptr;
    int16_t *storage_ = nullptr;
    size_t chunk_ = 0;
    size_t offset_ = 0;
    float hpf_mic_x1_ = 0.0f;
    float hpf_mic_y1_ = 0.0f;
    float hpf_ref_x1_ = 0.0f;
    float hpf_ref_y1_ = 0.0f;
    float agc_gain_ = 1.0f;
    float duck_gain_ = 1.0f;
    unsigned frames_processed_ = 0;
    bool opened_ = false;
};

} // namespace watch_audio
