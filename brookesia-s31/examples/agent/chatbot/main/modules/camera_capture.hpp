#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

/**
 * @brief Direct V4L2 capture of the on-board SC101IOT DVP camera on ESP32-S31.
 *
 * Pipeline (running on Core 1 to isolate WiFi/Audio on Core 0):
 *   /dev/video2 --V4L2 MMAP--> UYVY 1280x720 (full native sensor FOV)
 *       --ESP32-S31 HW PPA SRM (with automatic LUT fallback)--> RGB565 360x360
 *
 * Also supports on-demand HD RGB565 snapshots (720x720 / 1152x720) for the
 * ESP32-S31 hardware JPEG encoder.
 */
namespace camera_capture {

enum class Lease : uint32_t {
    Preview     = 1u << 0,
    WebStream   = 1u << 1,
    Snapshot    = 1u << 2,
    CloudStream = 1u << 3,
    Recording   = 1u << 4,
};

constexpr int kInWidth = 1280;
constexpr int kInHeight = 720;
constexpr int kOutWidth = 360;
constexpr int kOutHeight = 360;
constexpr size_t kFrameAlign = 64;
constexpr size_t kFrameBytes = ((kOutWidth * kOutHeight * sizeof(uint16_t)) + (kFrameAlign - 1)) & ~(kFrameAlign - 1);

/** Acquire a named camera lease; starts DVP capture on 0 -> non-zero transition. */
bool acquire(Lease lease);

/** Release a named camera lease; stops DVP capture only when active leases drop to 0. */
void release(Lease lease);

/** Bitmask of currently active leases. */
uint32_t active_leases();
bool has_lease(Lease lease);

/** Open the camera and start the capture task (shorthand for acquire(Lease::Preview)). */
bool start();

/** Release the watch preview lease (shorthand for release(Lease::Preview)). */
void stop();

/** Release a stopped capture session before the video service opens the same device. */
bool release_stopped_session();

void set_orientation(int mode);
int orientation();

/**
 * @brief Field of view:
 *   false = wide 1.0x (90%-100% of native 1280x720 sensor FOV, letterboxed on round panel)
 *   true  = fullscreen (720x720 center square of native 1280x720 -> 360x360 full circle)
 */
void set_fullscreen_crop(bool enable);
bool is_fullscreen_crop();

/**
 * @brief Digital zoom factor (1.0x .. 3.2x), applied consistently via HW PPA SRM
 *        to live preview, HD photo snapshots, and real-time MP4 recording.
 * @return Quantized active zoom factor applied by hardware.
 */
float set_zoom(float zoom);
float zoom();

bool is_running();

/** True while capture is running, holds a lease, or is starting/stopping. */
bool is_busy();

/** Returns true if hardware PPA SRM is actively accelerating frame conversion. */
bool using_hw_ppa();

/** Number of frames converted successfully since start(). */
uint32_t frame_count();

/** Number of frames that were dropped because get_frame() was not keeping up. */
uint32_t drop_count();

/**
 * @brief Copy the most recent RGB565 preview frame into @p dst.
 */
bool get_frame(uint16_t *dst, int dst_stride);

/**
 * @brief Copy the latest converted frame to a buffer owned exclusively by the UI.
 */
bool copy_preview_frame(uint16_t *ui_buf, int *y_begin = nullptr, int *y_end = nullptr);

/**
 * @brief Zero-copy triple-buffer pointer swap of the latest preview frame (both buffers must be kFrameBytes PSRAM).
 */
bool swap_preview_frame(uint16_t *&ui_buf, int *y_begin = nullptr, int *y_end = nullptr);

struct RecordingFrame {
    uint32_t sequence = 0;
    int64_t captured_us = 0;
    int64_t convert_us = 0;
};

// After a successful start the recorder owns only its current frame. Staging
// swaps with it in wait_record_frame(). stop_record_frames() returns staging
// to the caller, or nullptr when capture retained it for a pending DMA.
bool start_record_frames(uint8_t *staging, int width, int height, bool fullscreen);
bool wait_record_frame(uint8_t *&dst, RecordingFrame &frame);
uint8_t *stop_record_frames();

/**
 * @brief Capture a single HD RGB565 snapshot (1280x720 in wide mode, or
 *        720x720 in fullscreen mode) from the next V4L2 frame using HW PPA SRM
 *        (or CPU fallback). Caller MUST release *out_rgb565 with
 *        release_hd_snapshot().
 */
bool capture_hd_snapshot(uint16_t **out_rgb565, int *out_w, int *out_h, uint32_t timeout_ms = 500);

/** Release a buffer returned by capture_hd_snapshot() (or any PSRAM fallback buffer). */
void release_hd_snapshot(uint16_t *buf);

/** Temporarily release the pre-reserved 1280x720 photo pool during HD video recording and restore it after. */
void suspend_hd_snapshot_pool();
void resume_hd_snapshot_pool();

/**
 * @brief Capture and JPEG-encode a frame using ESP32-S31 HW JPEG.
 *        Requires an active lease (e.g. Snapshot or WebStream).
 *        When @p hd is false, encodes the fast 360x360 preview frame without
 *        consuming the preview screen's dirty flag.
 */
bool capture_jpeg_frame(std::vector<uint8_t> &out_jpeg, int quality = 72, bool hd = false);

} // namespace camera_capture
