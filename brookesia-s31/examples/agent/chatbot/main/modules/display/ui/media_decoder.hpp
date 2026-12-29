/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "modules/storage/storage_manager.hpp"
#include "modules/display/ui/media_sort.hpp"

namespace media_decoder {

// The last video can finish while a call is ringing, before anyone accepts it.
void restore_video_agent_if_idle();

constexpr size_t kMaxJpegFrameBytes = 128 * 1024;
constexpr int kRoundScreenSize = 360;
constexpr int kRoundSafeRadius = 174; // Exact inscribed safe circle inside 360x360 round bezel

enum class FitMode : uint8_t {
    Auto = 0,           // Near-square (0.82..1.22, e.g. watch recordings) -> FillCircle (360x360);
                        // Landscape/Portrait (16:9, 4:3, 9:16) -> AdaptiveCircle (inscribed rect, zero clip)
    AdaptiveCircle = 1, // Largest aspect-preserving rect inscribed inside circular display (zero corner clip)
    FillCircle = 2,     // Center-cropped 360x360 filling the full round display
    Centered = 3,       // Aspect-preserving image across the central 360 px viewport
};

struct Viewport {
    int dst_w = 246;
    int dst_h = 246;
    int crop_x = 0;
    int crop_y = 0;
    int crop_w = 0;
    int crop_h = 0;
};

/* Resolve FitMode::Auto to concrete AdaptiveCircle or FillCircle based on source aspect ratio. */
FitMode resolve_fit_mode(int src_w, int src_h, FitMode mode);

/* Compute adaptive circular-screen video viewport for any source aspect ratio. */
Viewport compute_round_viewport(int src_w, int src_h, FitMode mode = FitMode::Auto);

/* Returns true for supported video extensions (.mp4, .m4v, .mjpg, .mjpeg). */
bool is_supported_video_file(const char *name);
bool is_mp4_file(const char *name);

constexpr bool valid_media_time(std::time_t value)
{
    return media_sort::valid_media_time(value);
}

// Use MP4 movie/track headers or filename dates when filesystem mtime is invalid; returns 0 if unknown.
std::time_t media_file_time(const char *path, std::time_t modified_at);
bool set_mp4_recording_time(const char *path, std::time_t captured_at);

/*
 * Legacy sequential MJPEG stream (retained for backwards compatibility with `.mjpg` recordings).
 */
struct MjpgStream {
    explicit MjpgStream(std::string filename);
    ~MjpgStream();

    bool open();
    size_t read_frame(bool loop = true);
    bool rewind();

    std::string path;
    FILE *file = nullptr;
    storage::SdAccess sd{false};
    uint8_t *jpeg = nullptr;
    std::array<uint8_t, 8192> block{};
    size_t read_pos = 0;
    size_t read_size = 0;
    size_t file_size = 0;
    size_t current_offset = 0;
    uint32_t frame_index = 0;
    uint32_t estimated_frames = 0;
    bool have_frame = false;

private:
    int read_byte();
};

/*
 * Unified asynchronous video player supporting `.mp4` (H.264 Baseline/Constrained + MJPEG)
 * and legacy `.mjpg`/`.mjpeg` recordings. Runs extraction & H.264/JPEG decoding on a dedicated
 * Core 1 worker (required for ESP32-S31 PIE SIMD instructions), paces frames to true PTS,
 * and scales every frame into an adaptive circular viewport in PSRAM double-buffers.
 */
struct VideoFrameInfo {
    std::shared_ptr<const uint16_t> pixels;
    int width = 0;
    int height = 0;
    int src_width = 0;
    int src_height = 0;
    uint32_t pts_ms = 0;
    uint32_t duration_ms = 0;
    uint32_t frame_index = 0;
    int progress_pct = 0;
    bool has_audio = false;
    bool looped = false;
    FitMode effective_fit = FitMode::AdaptiveCircle;
};

class VideoPlayer : public std::enable_shared_from_this<VideoPlayer> {
public:
    using FrameCallback = std::function<void(const VideoFrameInfo &)>;
    using ErrorCallback = std::function<void(const std::string &)>;
    using EndCallback = std::function<void()>;

    explicit VideoPlayer(std::string path);
    ~VideoPlayer();

    /* Start Core-1 decoding worker; callbacks are invoked from the worker thread
       (caller marshals UI updates onto LVGL via Display::send_display_task). */
    bool start(FitMode mode, FrameCallback on_frame, ErrorCallback on_error, EndCallback on_end = {},
               uint32_t initial_position = 0, bool paused = false);
    void stop();
    void seek(uint32_t position_ms);

    void set_paused(bool paused);
    bool is_paused() const { return paused_.load(std::memory_order_acquire); }

    void set_fit_mode(FitMode mode);
    FitMode fit_mode() const { return static_cast<FitMode>(fit_mode_.load(std::memory_order_acquire)); }

    bool has_audio() const { return has_audio_.load(std::memory_order_acquire); }
    uint32_t duration_ms() const { return duration_ms_.load(std::memory_order_acquire); }
    int src_width() const { return src_w_.load(std::memory_order_acquire); }
    int src_height() const { return src_h_.load(std::memory_order_acquire); }
    bool is_mp4() const { return is_mp4_; }
    const std::string &path() const { return path_; }

private:
    static void worker_entry(void *arg);
    void run_worker();
    void run_mp4_loop();
    void run_mjpg_loop();
    std::shared_ptr<uint16_t> writable_frame();

    std::string path_;
    bool is_mp4_ = false;
    FrameCallback on_frame_;
    ErrorCallback on_error_;
    EndCallback on_end_;

    std::atomic<bool> stop_req_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> running_{false};
    static constexpr uint32_t kNoSeek = UINT32_MAX;
    std::atomic<uint32_t> seek_request_{kNoSeek};
    std::atomic<uint8_t> fit_mode_{static_cast<uint8_t>(FitMode::Auto)};
    std::atomic<bool> fit_changed_{false};
    std::atomic<bool> has_audio_{false};
    std::atomic<uint32_t> duration_ms_{0};
    std::atomic<int> src_w_{0};
    std::atomic<int> src_h_{0};

    std::array<std::shared_ptr<uint16_t>, 3> frames_{};
};

/*
 * Standard MP4 camera recorder with H.264 Baseline and AAC-LC 16 kHz audio.
 * Video frames must be fed from Core 1; audio PCM can be fed concurrently from Core 0.
 */
class Mp4Recorder {
public:
    Mp4Recorder() = default;
    ~Mp4Recorder();

    enum class VideoCodec : uint8_t {
        Mjpeg = 0,
        H264 = 1,
    };

    struct FrameTimes {
        int64_t encode_us = 0;
        int64_t mux_us = 0;
    };

    bool begin(const std::string &partial_path, int out_w, int out_h, int fps,
               bool enable_audio = true, VideoCodec codec = VideoCodec::Mjpeg);
    bool write_rgb565_frame(const uint16_t *rgb565, size_t bytes, uint32_t pts_ms,
                            FrameTimes &times, int jpeg_quality = 72);
    bool write_i420_frame(uint8_t *i420, size_t bytes, uint32_t pts_ms, FrameTimes &times);
    bool write_audio_pcm_16k(const int16_t *samples, size_t sample_count, uint32_t pts_ms);
    bool finish();
    void abort();

    bool audio_enabled() const { return audio_enabled_; }
    uint32_t frames_written() const { return frames_written_.load(std::memory_order_acquire); }
    uint32_t audio_packets_written() const { return audio_packets_.load(std::memory_order_acquire); }

private:
    struct PendingAudioPkt {
        std::vector<uint8_t> data;
        uint32_t pts_ms = 0;
    };

    bool open_muxer_locked();
    bool flush_pending_audio_locked();
    bool close_resources(bool keep_file);

    std::mutex mux_mu_;
    std::string path_;
    int out_w_ = 640;
    int out_h_ = 352;
    int fps_ = 20;
    VideoCodec codec_ = VideoCodec::Mjpeg;
    bool audio_enabled_ = false;
    bool video_stream_added_ = false;
    bool audio_stream_added_ = false;
    std::atomic<uint32_t> frames_written_{0};
    std::atomic<uint32_t> audio_packets_{0};
    uint32_t last_video_pts_ms_ = 0;

    void *h264_enc_ = nullptr;
    void *aac_enc_ = nullptr;
    void *muxer_ = nullptr;
    int video_stream_idx_ = 0;
    int audio_stream_idx_ = 0;
    int aac_in_samples_ = 1024;
    int aac_out_cap_ = 1536;
    uint8_t *bs_buf_ = nullptr;
    size_t bs_cap_ = 0;
    uint8_t *aac_out_buf_ = nullptr;
    std::vector<int16_t> pcm_accum_;
    uint64_t audio_samples_fed_ = 0;
    std::vector<PendingAudioPkt> pending_audio_;
};

/*
 * Decode a photo (.jpg/.jpeg) OR first frame of a video (.mp4/.mjpg) into a
 * square RGB565 thumbnail. Safe to call from ANY core (automatically trampolines
 * H.264 MP4 decode onto Core 1 for S31 PIE SIMD safety).
 */
bool decode_square_thumbnail_rgb565(const char *path, bool is_video,
                                    uint16_t *dst_square, int thumb_size,
                                    int *est_duration_sec = nullptr,
                                    uint32_t corner_bg_hex = 0x181C21);

/* Decode first frame of any video (.mp4 or .mjpg) into dst_rgb565 (<= max_w x max_h). */
bool decode_video_first_frame_rgb565(const char *path, uint16_t *dst_rgb565,
                                     int max_w, int max_h, int *out_w, int *out_h,
                                     int *duration_sec = nullptr);

} // namespace media_decoder
