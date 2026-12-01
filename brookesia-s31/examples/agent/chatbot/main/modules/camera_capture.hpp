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

bool is_running();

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
 * @brief Zero-copy triple-buffer handoff: swaps @p *ui_buf with the newest
 *        converted frame buffer.
 */
bool swap_frame(uint16_t **ui_buf, int *y_begin = nullptr, int *y_end = nullptr);

/**
 * @brief Capture a single HD RGB565 snapshot (720x720 in fullscreen mode, or
 *        1152x720 in wide mode) from the next V4L2 frame using HW PPA SRM (or
 *        CPU fallback). Caller must free *out_rgb565 with heap_caps_free().
 */
bool capture_hd_snapshot(uint16_t **out_rgb565, int *out_w, int *out_h, uint32_t timeout_ms = 500);

/**
 * @brief Capture and JPEG-encode a frame using ESP32-S31 HW JPEG.
 *        Requires an active lease (e.g. Snapshot or WebStream).
 *        When @p hd is false, encodes the fast 360x360 preview frame without
 *        consuming the preview screen's dirty flag.
 */
bool capture_jpeg_frame(std::vector<uint8_t> &out_jpeg, int quality = 72, bool hd = false);

} // namespace camera_capture
