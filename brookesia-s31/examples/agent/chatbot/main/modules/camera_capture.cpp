#include "modules/camera_capture.hpp"
#include "modules/camera_preview.hpp"
#include "modules/hw_jpeg.hpp"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "driver/ppa.h"
#include "esp_board_manager.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_ioctl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "linux/videodev2.h"

namespace camera_capture {
namespace {

constexpr const char *TAG = "CamCapture";
constexpr int kBufferCount = 2;
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
constexpr int kFirstFrameWaitMs = 1000;
constexpr int kFirstFrameProbeMs = 450;
// SC101IOT retains the pointer given to VIDIOC_S_SENSOR_FMT.
esp_cam_sensor_format_t s_recovery_sensor_format{};
#else
constexpr int kFirstFrameWaitMs = 2000;
#endif

struct MappedBuffer {
    void *start = nullptr;
    size_t length = 0;
};

struct XSample {
    uint16_t pair_off;
    uint16_t y_off;
};

std::atomic<bool> s_running{false};
std::atomic<uint32_t> s_leases{0};
bool s_board_cam_inited = false;
int s_fd = -1;
std::vector<MappedBuffer> s_buffers;
std::mutex s_lifecycle_mutex;
std::mutex s_jpeg_buf_mutex;
uint16_t *s_jpeg_copy_buf = nullptr;
TaskHandle_t s_capture_task = nullptr;
SemaphoreHandle_t s_task_exited_sem = nullptr;
SemaphoreHandle_t s_mutex = nullptr;
uint16_t *s_latest = nullptr;
uint16_t *s_staging = nullptr;
std::atomic<uint32_t> s_frames{0};
std::atomic<uint32_t> s_drops{0};
// Hardware PPA SRM client (non-blocking with timeout + automatic CPU LUT fallback)
ppa_client_handle_t s_ppa_srm = nullptr;
SemaphoreHandle_t s_ppa_done_sem = nullptr;
bool s_ppa_pending = false;
uint16_t *s_ppa_pending_snapshot = nullptr;
std::atomic<bool> s_use_ppa{true};
std::atomic<bool> s_ppa_logged_mode{false};

// On-demand HD snapshot handoff (requested from async shutter task, fulfilled by capture_task)
SemaphoreHandle_t s_snap_mutex = nullptr;
SemaphoreHandle_t s_snap_done_sem = nullptr;
std::mutex s_snap_state_mutex;
std::atomic<uint32_t> s_snap_request_id{0};
uint32_t s_next_snap_id = 0;
uint16_t *s_snap_buf = nullptr;
int s_snap_w = 0;
int s_snap_h = 0;

// The capture task owns all stream ioctls. A finite DQBUF timeout lets it observe stop requests.
constexpr int kDqbufTimeoutMs = 100;
constexpr int64_t kStreamingStallUs = 2000000;
bool s_frame_dirty = false;
int s_latest_y_begin = 0;
int s_latest_y_end = kOutHeight;

uint32_t s_frame_width = kInWidth;
uint32_t s_frame_height = kInHeight;
uint32_t s_in_fourcc = 0;
uint32_t s_frame_stride = 0;
std::atomic<int> s_orientation{1};          // 0=none 1=mirror_x 2=mirror_y 3=180
std::atomic<bool> s_fullscreen_crop{false}; // false = wide 1.0x (full sensor FOV)

// Keep large LUTs (~11 KB) in PSRAM so internal SRAM stays generous for audio/DMA.
constexpr int kClipBias = 280;
constexpr int kClipSize = 832;

struct ConvertLuts {
    int16_t y_tab[256];
    int16_t vr_tab[256];
    int16_t ug_tab[256];
    int16_t vg_tab[256];
    int16_t ub_tab[256];
    uint16_t clip_r5[kClipSize];
    uint16_t clip_g6[kClipSize];
    uint16_t clip_b5[kClipSize];
    uint16_t circle_x0[kOutHeight];
    uint16_t circle_x1[kOutHeight];
    XSample x_lut[kOutWidth];
    XSample x_lut_flip[kOutWidth];
    int16_t y_lut[kOutHeight];
    int16_t y_lut_flip[kOutHeight];
};

ConvertLuts *s_luts = nullptr;
uint16_t s_line_buf[kOutWidth];

bool IRAM_ATTR on_ppa_srm_done(ppa_client_handle_t client, ppa_event_data_t *event_data, void *user_data)
{
    (void)client;
    (void)event_data;
    (void)user_data;
    BaseType_t hp_woken = pdFALSE;
    if (s_ppa_done_sem != nullptr) {
        xSemaphoreGiveFromISR(s_ppa_done_sem, &hp_woken);
    }
    return hp_woken == pdTRUE;
}

bool ensure_ppa_srm()
{
    if (!s_use_ppa.load()) {
        return false;
    }
    if (s_ppa_srm != nullptr) {
        return true;
    }
    if (s_ppa_done_sem == nullptr) {
        s_ppa_done_sem = xSemaphoreCreateBinary();
        if (s_ppa_done_sem == nullptr) {
            s_use_ppa.store(false);
            return false;
        }
    }
    ppa_client_config_t cfg = {};
    cfg.oper_type = PPA_OPERATION_SRM;
    cfg.max_pending_trans_num = 1;
    cfg.data_burst_length = PPA_DATA_BURST_LENGTH_128;
    esp_err_t err = ppa_register_client(&cfg, &s_ppa_srm);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PPA SRM register failed (%s), using CPU LUT", esp_err_to_name(err));
        s_ppa_srm = nullptr;
        s_use_ppa.store(false);
        return false;
    }
    ppa_event_callbacks_t cbs = {
        .on_trans_done = on_ppa_srm_done,
    };
    err = ppa_client_register_event_callbacks(s_ppa_srm, &cbs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PPA SRM callback register failed (%s), using CPU LUT", esp_err_to_name(err));
        ppa_unregister_client(s_ppa_srm);
        s_ppa_srm = nullptr;
        s_use_ppa.store(false);
        return false;
    }
    ESP_LOGI(TAG, "ESP32-S31 HW PPA SRM engine registered");
    return true;
}

bool wait_for_ppa(uint32_t timeout_ms, const char *operation)
{
    if (xSemaphoreTake(s_ppa_done_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        return true;
    }

    ESP_LOGE(TAG, "PPA %s timed out; stopping capture and retaining DMA buffers", operation);
    s_use_ppa.store(false);
    s_ppa_pending = true;
    s_running.store(false, std::memory_order_release);
    return false;
}

bool init_luts()
{
    if (s_luts != nullptr) {
        return true;
    }

    s_luts = static_cast<ConvertLuts *>(heap_caps_aligned_alloc(
                 kFrameAlign, (sizeof(ConvertLuts) + kFrameAlign - 1) & ~(kFrameAlign - 1),
                 MALLOC_CAP_SPIRAM));
    if (s_luts == nullptr) {
        ESP_LOGE(TAG, "failed to allocate convert LUTs in PSRAM");
        return false;
    }

    for (int i = 0; i < 256; ++i) {
        int c = i - 16;
        if (c < 0) c = 0;
        s_luts->y_tab[i] = static_cast<int16_t>((298 * c + 128) >> 8);
        int d = i - 128;
        s_luts->vr_tab[i] = static_cast<int16_t>((409 * d) >> 8);
        s_luts->ug_tab[i] = static_cast<int16_t>((-100 * d) >> 8);
        s_luts->vg_tab[i] = static_cast<int16_t>((-208 * d) >> 8);
        s_luts->ub_tab[i] = static_cast<int16_t>((516 * d) >> 8);
    }
    for (int i = 0; i < kClipSize; ++i) {
        int v = i - kClipBias;
        if (v < 0) v = 0;
        else if (v > 255) v = 255;
        s_luts->clip_r5[i] = static_cast<uint16_t>((v & 0xF8) << 8);
        s_luts->clip_g6[i] = static_cast<uint16_t>((v & 0xFC) << 3);
        s_luts->clip_b5[i] = static_cast<uint16_t>(v >> 3);
    }

    constexpr int kCenter = kOutHeight / 2;
    constexpr int kRadius = kCenter + 2;
    constexpr int kR2 = kRadius * kRadius;
    for (int y = 0; y < kOutHeight; ++y) {
        int dy = y - kCenter;
        int rem = kR2 - dy * dy;
        if (rem <= 0) {
            s_luts->circle_x0[y] = kCenter;
            s_luts->circle_x1[y] = kCenter;
        } else {
            int half = static_cast<int>(std::sqrt(static_cast<double>(rem))) + 1;
            int x0 = kCenter - half;
            int x1 = kCenter + half;
            if (x0 < 0) x0 = 0;
            if (x1 > kOutWidth) x1 = kOutWidth;
            s_luts->circle_x0[y] = static_cast<uint16_t>(x0);
            s_luts->circle_x1[y] = static_cast<uint16_t>(x1);
        }
    }
    return true;
}

void cleanup_buffers()
{
    for (auto &buf : s_buffers) {
        if (buf.start != nullptr && buf.length > 0) {
            munmap(buf.start, buf.length);
        }
        buf.start = nullptr;
        buf.length = 0;
    }
    s_buffers.clear();
}

void close_camera()
{
    if (s_fd >= 0) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(s_fd, VIDIOC_STREAMOFF, &type);
        cleanup_buffers();
        close(s_fd);
        s_fd = -1;
    }
}

bool stop_capture()
{
    s_running.store(false, std::memory_order_release);
    if (s_capture_task) {
        if (xSemaphoreTake(s_task_exited_sem, pdMS_TO_TICKS(600)) != pdTRUE) {
            ESP_LOGW(TAG, "Capture still owns the stream; deferring cleanup until it exits");
            return false;
        }
        vTaskDeleteWithCaps(s_capture_task);
        s_capture_task = nullptr;
    }
    if (s_ppa_pending) {
        // The DVP slot and the PPA destination still belong to the hardware.
        if (xSemaphoreTake(s_ppa_done_sem, 0) != pdTRUE) {
            return false;
        }
        heap_caps_free(s_ppa_pending_snapshot);
        s_ppa_pending_snapshot = nullptr;
        s_ppa_pending = false;
        close_camera();
    }
    {
        std::lock_guard<std::mutex> copy_lock(s_jpeg_buf_mutex);
        heap_caps_free(s_jpeg_copy_buf);
        s_jpeg_copy_buf = nullptr;
    }
    return true;
}

void map_orientation_to_ppa(int orient, ppa_srm_rotation_angle_t *rot, bool *mx, bool *my)
{
    switch (orient & 3) {
    case 1:
        *rot = PPA_SRM_ROTATION_ANGLE_0;
        *mx = true;
        *my = false;
        break;
    case 2:
        *rot = PPA_SRM_ROTATION_ANGLE_0;
        *mx = false;
        *my = true;
        break;
    case 3:
        *rot = PPA_SRM_ROTATION_ANGLE_180;
        *mx = false;
        *my = false;
        break;
    default:
        *rot = PPA_SRM_ROTATION_ANGLE_0;
        *mx = false;
        *my = false;
        break;
    }
}

ppa_srm_color_mode_t fourcc_to_ppa_in_cm(uint32_t fourcc)
{
    if (fourcc == V4L2_PIX_FMT_YUYV) return PPA_SRM_COLOR_MODE_YUV422_YUYV;
    if (fourcc == V4L2_PIX_FMT_VYUY) return PPA_SRM_COLOR_MODE_YUV422_VYUY;
    if (fourcc == V4L2_PIX_FMT_YVYU) return PPA_SRM_COLOR_MODE_YUV422_YVYU;
    return PPA_SRM_COLOR_MODE_YUV422_UYVY;
}

struct PackedYuv422 {
    int y;
    int u;
    int v;
};

constexpr PackedYuv422 packed_yuv(uint32_t fourcc)
{
    switch (fourcc) {
    case V4L2_PIX_FMT_UYVY: return {1, 0, 2};
    case V4L2_PIX_FMT_VYUY: return {1, 2, 0};
    case V4L2_PIX_FMT_YUYV: return {0, 1, 3};
    case V4L2_PIX_FMT_YVYU: return {0, 3, 1};
    default: return {-1, 0, 0};
    }
}

static_assert(packed_yuv(V4L2_PIX_FMT_UYVY).y == 1 && packed_yuv(V4L2_PIX_FMT_VYUY).u == 2);
static_assert(packed_yuv(V4L2_PIX_FMT_YUYV).v == 3 && packed_yuv(V4L2_PIX_FMT_YVYU).y == 0);

/* Hardware PPA SRM path: UYVY (1280x720 or 640x480) -> RGB565 360x360 in one DMA pass. */
bool convert_frame_ppa(const MappedBuffer &buffer, int in_w, int in_h, bool fullscreen,
                       int orient, uint16_t *dst, int *out_y_begin, int *out_y_end)
{
    if (!ensure_ppa_srm()) {
        return false;
    }

    int block_w = 0;
    int block_h = 0;
    int off_x = 0;
    int off_y = 0;
    float scale = 0.5f;
    int out_w = kOutWidth;
    int out_h = kOutHeight;
    int dst_off_y = 0;

    if (fullscreen) {
        if (in_w >= 720 && in_h >= 720) {
            /* Native 1280x720 -> center 720x720 scaled by exact 8/16 (0.5) -> 360x360 */
            block_w = 720;
            block_h = 720;
            off_x = ((in_w - block_w) / 2) & ~1;
            off_y = (in_h - block_h) / 2;
            scale = 8.0f / 16.0f;
            out_w = 360;
            out_h = 360;
            dst_off_y = 0;
        } else {
            /* 640x480 fallback -> center 480x480 scaled by exact 12/16 (0.75) -> 360x360 */
            block_w = 480;
            block_h = 480;
            off_x = ((in_w - block_w) / 2) & ~1;
            off_y = (in_h - block_h) / 2;
            scale = 12.0f / 16.0f;
            out_w = 360;
            out_h = 360;
            dst_off_y = 0;
        }
    } else {
        if (in_w >= 1152 && in_h >= 720) {
            /* Native 1280x720 wide 1.0x: 1152x720 (90% H, 100% V) * 5/16 -> exact 360x225 */
            block_w = 1152;
            block_h = 720;
            off_x = ((in_w - block_w) / 2) & ~1; /* 64 */
            off_y = (in_h - block_h) / 2;        /* 0 */
            scale = 5.0f / 16.0f;
            out_w = 360;
            out_h = 225;
            /* Gently lift wide 1.0x frame by 17 px (50..275 instead of 67..292) so the bottom
               shutter bar sits cleanly below the viewfinder while keeping top status room balanced. */
            dst_off_y = 50;
        } else {
            /* 640x480 fallback -> 640x480 * 9/16 -> exact 360x270 */
            block_w = in_w & ~1;
            block_h = in_h;
            off_x = 0;
            off_y = 0;
            scale = 9.0f / 16.0f;
            out_w = (block_w * 9) / 16;
            out_h = (block_h * 9) / 16;
            dst_off_y = std::max(0, (kOutHeight - out_h) / 2 - 12);
        }
    }

    static bool s_ppa_last_fullscreen = false;
    static int s_ppa_clear_bars = 3;
    if (s_ppa_last_fullscreen != fullscreen) {
        s_ppa_last_fullscreen = fullscreen;
        s_ppa_clear_bars = 3;
    }
    if (s_ppa_clear_bars > 0) {
        if (dst_off_y > 0) {
            memset(dst, 0, static_cast<size_t>(dst_off_y) * kOutWidth * sizeof(uint16_t));
        }
        int end_y = dst_off_y + out_h;
        if (end_y < kOutHeight) {
            memset(dst + static_cast<size_t>(end_y) * kOutWidth, 0,
                   static_cast<size_t>(kOutHeight - end_y) * kOutWidth * sizeof(uint16_t));
        }
        esp_cache_msync(dst, kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        s_ppa_clear_bars--;
    }

    ppa_srm_rotation_angle_t rot = PPA_SRM_ROTATION_ANGLE_0;
    bool mx = false, my = false;
    map_orientation_to_ppa(orient, &rot, &mx, &my);

    ppa_srm_oper_config_t cfg = {};
    cfg.in.buffer = buffer.start;
    cfg.in.pic_w = s_frame_stride / 2;
    cfg.in.pic_h = static_cast<uint32_t>(in_h);
    cfg.in.block_w = static_cast<uint32_t>(block_w);
    cfg.in.block_h = static_cast<uint32_t>(block_h);
    cfg.in.block_offset_x = static_cast<uint32_t>(off_x);
    cfg.in.block_offset_y = static_cast<uint32_t>(off_y);
    cfg.in.srm_cm = fourcc_to_ppa_in_cm(s_in_fourcc);
    cfg.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
    cfg.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;

    cfg.out.buffer = dst;
    cfg.out.buffer_size = kFrameBytes;
    cfg.out.pic_w = kOutWidth;
    cfg.out.pic_h = kOutHeight;
    cfg.out.block_offset_x = static_cast<uint32_t>((kOutWidth - out_w) / 2);
    cfg.out.block_offset_y = static_cast<uint32_t>(dst_off_y);
    cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

    cfg.rotation_angle = rot;
    cfg.scale_x = scale;
    cfg.scale_y = scale;
    cfg.mirror_x = mx;
    cfg.mirror_y = my;
    cfg.rgb_swap = false;
    cfg.byte_swap = false;
    cfg.mode = PPA_TRANS_MODE_NON_BLOCKING;

    xSemaphoreTake(s_ppa_done_sem, 0);
    esp_err_t err = ppa_do_scale_rotate_mirror(s_ppa_srm, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PPA SRM submit failed (%s), switching to CPU LUT", esp_err_to_name(err));
        s_use_ppa.store(false);
        return false;
    }

    if (!wait_for_ppa(150, "preview")) {
        return false;
    }

    esp_cache_msync(dst, kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);

    *out_y_begin = dst_off_y;
    *out_y_end = dst_off_y + out_h;
    if (!s_ppa_logged_mode.exchange(true)) {
        ESP_LOGI(TAG, "HW PPA SRM active: %dx%d (crop %dx%d @ %d,%d) -> %dx%d",
                 in_w, in_h, block_w, block_h, off_x, off_y, out_w, out_h);
    }
    return true;
}

void finish_snapshot(uint32_t request_id, uint16_t *buffer, int width, int height)
{
    std::lock_guard lock(s_snap_state_mutex);
    if (s_snap_request_id.load(std::memory_order_relaxed) != request_id) {
        heap_caps_free(buffer);
        return;
    }
    s_snap_buf = buffer;
    s_snap_w = (buffer != nullptr) ? width : 0;
    s_snap_h = (buffer != nullptr) ? height : 0;
    s_snap_request_id.store(0, std::memory_order_release);
    xSemaphoreGive(s_snap_done_sem);
}

void fulfill_hd_snapshot(const MappedBuffer &buffer, int in_w, int in_h, bool fullscreen, int orient,
                         uint32_t request_id)
{
    int snap_w = fullscreen ? ((in_w < in_h) ? in_w : in_h) : (in_w & ~15);
    int snap_h = fullscreen ? snap_w : (in_h & ~15);
    snap_w &= ~15;
    snap_h &= ~15;
    if (snap_w <= 0 || snap_h <= 0) {
        finish_snapshot(request_id, nullptr, 0, 0);
        return;
    }
    const size_t snap_bytes = ((static_cast<size_t>(snap_w) * snap_h * sizeof(uint16_t)) + kFrameAlign - 1) & ~(kFrameAlign - 1);
    uint16_t *out = static_cast<uint16_t *>(heap_caps_aligned_alloc(kFrameAlign, snap_bytes, MALLOC_CAP_SPIRAM));
    if (out == nullptr) {
        finish_snapshot(request_id, nullptr, 0, 0);
        return;
    }

    const int off_x = ((in_w - snap_w) / 2) & ~1;
    const int off_y = (in_h - snap_h) / 2;
    bool done_hw = false;

    if (s_frame_stride % 2 == 0 && ensure_ppa_srm()) {
        ppa_srm_rotation_angle_t rot = PPA_SRM_ROTATION_ANGLE_0;
        bool mx = false, my = false;
        map_orientation_to_ppa(orient, &rot, &mx, &my);

        ppa_srm_oper_config_t cfg = {};
        cfg.in.buffer = buffer.start;
        cfg.in.pic_w = s_frame_stride / 2;
        cfg.in.pic_h = static_cast<uint32_t>(in_h);
        cfg.in.block_w = static_cast<uint32_t>(snap_w);
        cfg.in.block_h = static_cast<uint32_t>(snap_h);
        cfg.in.block_offset_x = static_cast<uint32_t>(off_x);
        cfg.in.block_offset_y = static_cast<uint32_t>(off_y);
        cfg.in.srm_cm = fourcc_to_ppa_in_cm(s_in_fourcc);
        cfg.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
        cfg.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;

        cfg.out.buffer = out;
        cfg.out.buffer_size = static_cast<uint32_t>(snap_bytes);
        cfg.out.pic_w = static_cast<uint32_t>(snap_w);
        cfg.out.pic_h = static_cast<uint32_t>(snap_h);
        cfg.out.block_offset_x = 0;
        cfg.out.block_offset_y = 0;
        cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

        cfg.rotation_angle = rot;
        cfg.scale_x = 1.0f;
        cfg.scale_y = 1.0f;
        cfg.mirror_x = mx;
        cfg.mirror_y = my;
        cfg.mode = PPA_TRANS_MODE_NON_BLOCKING;

        xSemaphoreTake(s_ppa_done_sem, 0);
        esp_err_t perr = ppa_do_scale_rotate_mirror(s_ppa_srm, &cfg);
        if (perr == ESP_OK) {
            if (!wait_for_ppa(300, "snapshot")) {
                s_ppa_pending_snapshot = out;
                finish_snapshot(request_id, nullptr, 0, 0);
                return;
            }
            esp_cache_msync(out, snap_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            done_hw = true;
        }
    }

    if (s_snap_request_id.load(std::memory_order_acquire) != request_id) {
        heap_caps_free(out);
        return;
    }
    if (!done_hw) {
        ConvertLuts &lut = *s_luts;
        const auto format = packed_yuv(s_in_fourcc);
        const bool flip_x = (orient == 1) || (orient == 3);
        const bool flip_y = (orient == 2) || (orient == 3);
        const uint8_t *src = static_cast<const uint8_t *>(buffer.start);
        const auto stride = s_frame_stride;
        for (int dy = 0; dy < snap_h; ++dy) {
            const int sy = off_y + (flip_y ? (snap_h - 1 - dy) : dy);
            const uint8_t *row = src + static_cast<size_t>(sy) * stride;
            uint16_t *line = out + static_cast<size_t>(dy) * snap_w;
            for (int dx = 0; dx < snap_w; ++dx) {
                const int sx = off_x + (flip_x ? (snap_w - 1 - dx) : dx);
                const uint8_t *pair = row + ((sx & ~1) * 2);
                const int yv = lut.y_tab[pair[format.y + (sx & 1) * 2]] + kClipBias;
                const uint8_t u = pair[format.u];
                const uint8_t v = pair[format.v];
                line[dx] = lut.clip_r5[yv + lut.vr_tab[v]] |
                           lut.clip_g6[yv + lut.ug_tab[u] + lut.vg_tab[v]] |
                           lut.clip_b5[yv + lut.ub_tab[u]];
            }
        }
        esp_cache_msync(out, snap_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }

    finish_snapshot(request_id, out, snap_w, snap_h);
}

// Fast LUT-based packed YUV422 -> RGB565 fallback converter with circular mask.
void convert_frame_cpu(const MappedBuffer &buffer, int in_w, int in_h, bool fullscreen,
                       int orient, uint16_t *dst, int *out_y_begin, int *out_y_end)
{
    if (!init_luts()) {
        return;
    }
    ConvertLuts &lut = *s_luts;
    const auto stride = s_frame_stride;
    const auto format = packed_yuv(s_in_fourcc);
    const bool flip_x = (orient == 1) || (orient == 3);
    const bool flip_y = (orient == 2) || (orient == 3);
    const uint8_t *src = static_cast<const uint8_t *>(buffer.start);

    static int s_lut_in_w = 0;
    static int s_lut_in_h = 0;
    static bool s_lut_fullscreen = false;
    static int s_lut_luma = -1;
    static int s_lut_begin = 0;
    static int s_lut_end = kOutHeight;
    static int s_clear_bars_remaining = 3;

    if (s_lut_in_w != in_w || s_lut_in_h != in_h || s_lut_fullscreen != fullscreen || s_lut_luma != format.y) {
        auto make_xsample = [format](int sx) -> XSample {
            uint16_t pair_off = static_cast<uint16_t>((sx & ~1) * 2);
            uint16_t y_off = static_cast<uint16_t>(pair_off + format.y + (sx & 1) * 2);
            return {pair_off, y_off};
        };

        if (fullscreen) {
            const int crop = (in_w < in_h) ? in_w : in_h;
            const int crop_x0 = (in_w - crop) / 2;
            const int crop_y0 = (in_h - crop) / 2;
            for (int i = 0; i < kOutWidth; ++i) {
                int sx = crop_x0 + (i * crop) / kOutWidth;
                if (sx < 0) sx = 0; else if (sx >= in_w) sx = in_w - 1;
                int sx_f = crop_x0 + crop - 1 - (i * crop) / kOutWidth;
                if (sx_f < 0) sx_f = 0; else if (sx_f >= in_w) sx_f = in_w - 1;
                lut.x_lut[i] = make_xsample(sx);
                lut.x_lut_flip[i] = make_xsample(sx_f);
            }
            for (int i = 0; i < kOutHeight; ++i) {
                int sy = crop_y0 + (i * crop) / kOutHeight;
                if (sy < 0) sy = 0; else if (sy >= in_h) sy = in_h - 1;
                int sy_f = crop_y0 + crop - 1 - (i * crop) / kOutHeight;
                if (sy_f < 0) sy_f = 0; else if (sy_f >= in_h) sy_f = in_h - 1;
                lut.y_lut[i] = static_cast<int16_t>(sy);
                lut.y_lut_flip[i] = static_cast<int16_t>(sy_f);
            }
            s_lut_begin = 0;
            s_lut_end = kOutHeight;
        } else {
            int fit_h = (kOutWidth * in_h) / in_w;
            if (fit_h > kOutHeight) fit_h = kOutHeight;
            if (fit_h < 1) fit_h = 1;
            s_lut_begin = (kOutHeight - fit_h) / 2;
            s_lut_end = s_lut_begin + fit_h;
            for (int i = 0; i < kOutWidth; ++i) {
                int sx = (i * in_w) / kOutWidth;
                if (sx >= in_w) sx = in_w - 1;
                int sx_f = in_w - 1 - sx;
                lut.x_lut[i] = make_xsample(sx);
                lut.x_lut_flip[i] = make_xsample(sx_f);
            }
            for (int i = s_lut_begin; i < s_lut_end; ++i) {
                int sy = ((i - s_lut_begin) * in_h) / fit_h;
                if (sy >= in_h) sy = in_h - 1;
                lut.y_lut[i] = static_cast<int16_t>(sy);
                lut.y_lut_flip[i] = static_cast<int16_t>(in_h - 1 - sy);
            }
        }
        s_lut_in_w = in_w;
        s_lut_in_h = in_h;
        s_lut_fullscreen = fullscreen;
        s_lut_luma = format.y;
        s_clear_bars_remaining = 3;
    }

    if (s_clear_bars_remaining > 0) {
        if (s_lut_begin > 0) {
            memset(dst, 0, static_cast<size_t>(s_lut_begin) * kOutWidth * sizeof(uint16_t));
        }
        if (s_lut_end < kOutHeight) {
            memset(dst + static_cast<size_t>(s_lut_end) * kOutWidth, 0,
                   static_cast<size_t>(kOutHeight - s_lut_end) * kOutWidth * sizeof(uint16_t));
        }
        s_clear_bars_remaining--;
    }

    const XSample *x_lut = flip_x ? lut.x_lut_flip : lut.x_lut;
    const int16_t *y_lut = flip_y ? lut.y_lut_flip : lut.y_lut;
    for (int dy = s_lut_begin; dy < s_lut_end; ++dy) {
        const int x0 = lut.circle_x0[dy];
        const int x1 = lut.circle_x1[dy];
        if (x0 >= x1) continue;
        const int sy = y_lut[dy];
        const uint8_t *row = src + static_cast<size_t>(sy) * stride;
        uint16_t *line = dst + static_cast<size_t>(dy) * kOutWidth;

        for (int dx = x0; dx < x1; ++dx) {
            const XSample s = x_lut[dx];
            const uint8_t *pair = row + s.pair_off;
            const int yv = lut.y_tab[row[s.y_off]] + kClipBias;
            const uint8_t u = pair[format.u];
            const uint8_t v = pair[format.v];
            s_line_buf[dx] = lut.clip_r5[yv + lut.vr_tab[v]] |
                             lut.clip_g6[yv + lut.ug_tab[u] + lut.vg_tab[v]] |
                             lut.clip_b5[yv + lut.ub_tab[u]];
        }
        memcpy(line + x0, s_line_buf + x0, static_cast<size_t>(x1 - x0) * sizeof(uint16_t));
    }

    *out_y_begin = s_lut_begin;
    *out_y_end = s_lut_end;
}

void convert_frame(const MappedBuffer &buffer)
{
    if (s_staging == nullptr || buffer.start == nullptr) {
        return;
    }

    int in_w = static_cast<int>(s_frame_width);
    int in_h = static_cast<int>(s_frame_height);
    if (in_w <= 0 || in_h <= 0) {
        return;
    }
    const auto stride = s_frame_stride;
    const size_t need = static_cast<size_t>(stride) * in_h;
    if (need > buffer.length) {
        in_h = static_cast<int>(buffer.length / stride);
        if (in_h <= 0) {
            return;
        }
    }

    static bool logged_geometry = false;
    if (!logged_geometry) {
        logged_geometry = true;
        ESP_LOGI(TAG, "convert geometry: %dx%d stride=%u buffer_len=%u", in_w, in_h, stride,
                 static_cast<unsigned>(buffer.length));
    }

    // DMA wrote into PSRAM: invalidate CPU cache (M2C) FIRST before PPA or CPU reads it.
    esp_cache_msync(buffer.start, buffer.length, ESP_CACHE_MSYNC_FLAG_DIR_M2C);

    const bool fullscreen = s_fullscreen_crop.load();
    const int orient = s_orientation.load();

    // Fulfill on-demand HD snapshot before returning buffer to DVP.
    if (const auto request = s_snap_request_id.load(std::memory_order_acquire)) {
        fulfill_hd_snapshot(buffer, in_w, in_h, fullscreen, orient, request);
    }
    if (!s_running.load(std::memory_order_acquire)) {
        return;
    }

    int y_begin = 0;
    int y_end = kOutHeight;
    const bool ok_ppa = stride % 2 == 0 &&
                        convert_frame_ppa(buffer, in_w, in_h, fullscreen, orient, s_staging, &y_begin, &y_end);
    if (!s_running.load(std::memory_order_acquire)) {
        return;
    }
    if (!ok_ppa) {
        convert_frame_cpu(buffer, in_w, in_h, fullscreen, orient, s_staging, &y_begin, &y_end);
    }

    if (xSemaphoreTake(s_mutex, 0) == pdTRUE) {
        std::swap(s_latest, s_staging);
        s_latest_y_begin = y_begin;
        s_latest_y_end = y_end;
        s_frame_dirty = true;
        xSemaphoreGive(s_mutex);
        s_frames++;
    } else {
        s_drops++;
    }
}

bool recover_stream()
{
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ESP_LOGW(TAG, "DVP stall detected, restarting the V4L2 stream");
    if (ioctl(s_fd, VIDIOC_STREAMOFF, &type) != 0) {
        ESP_LOGW(TAG, "VIDIOC_STREAMOFF failed during recovery: errno=%d", errno);
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    if (!s_running.load(std::memory_order_acquire)) {
        return false;
    }
    for (size_t i = 0; i < s_buffers.size(); ++i) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = static_cast<uint32_t>(i);
        if (ioctl(s_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGW(TAG, "VIDIOC_QBUF(%u) failed during recovery: errno=%d", static_cast<unsigned>(i), errno);
        }
    }
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed during recovery: errno=%d", errno);
        return false;
    }
    return true;
}

void capture_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "capture task started on core %d", xPortGetCoreID());

    int64_t conv_us_acc = 0;
    uint32_t conv_cnt = 0;
    int64_t last_stats_us = esp_timer_get_time();
    int64_t last_frame_us = last_stats_us;

    while (s_running.load(std::memory_order_acquire)) {
        if (s_fd < 0) {
            break;
        }

        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(s_fd, VIDIOC_DQBUF, &buf) != 0) {
            if (!s_running.load(std::memory_order_acquire)) {
                break;
            }
            const int64_t now_us = esp_timer_get_time();
            // Startup retries belong to start_locked(), after this worker has released the stream.
            if (s_frames.load(std::memory_order_relaxed) != 0 && now_us - last_frame_us >= kStreamingStallUs) {
                ESP_LOGW(TAG, "no frame for %lld ms, recovering",
                         static_cast<long long>((now_us - last_frame_us) / 1000));
                const bool recovered = recover_stream();
                last_frame_us = esp_timer_get_time();
                if (!recovered && s_running.load(std::memory_order_acquire)) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
            } else {
                vTaskDelay(1);
            }
            continue;
        }
        last_frame_us = esp_timer_get_time();

        if (!s_running.load(std::memory_order_acquire)) {
            break;
        }

        if (buf.index < s_buffers.size()) {
            int64_t t0 = esp_timer_get_time();
            convert_frame(s_buffers[buf.index]);
            conv_us_acc += (esp_timer_get_time() - t0);
            conv_cnt++;
        }

        int64_t now_us = esp_timer_get_time();
        if (now_us - last_stats_us >= 2000000) {
            uint32_t avg_us = (conv_cnt > 0) ? static_cast<uint32_t>(conv_us_acc / conv_cnt) : 0;
            ESP_LOGI(TAG, "capture stats: frames=%u drops=%u conv=%uus path=%s",
                     s_frames.load(), s_drops.load(), avg_us, using_hw_ppa() ? "HW_PPA" : "CPU_LUT");
            last_stats_us = now_us;
            conv_us_acc = 0;
            conv_cnt = 0;
        }

        if (!s_running.load(std::memory_order_acquire)) {
            break;
        }

        if (ioctl(s_fd, VIDIOC_QBUF, &buf) != 0) {
            if (!s_running.load(std::memory_order_acquire)) {
                break;
            }
            ESP_LOGE(TAG, "VIDIOC_QBUF failed: errno=%d", errno);
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }

    if (!s_ppa_pending) {
        close_camera();
    }
    ESP_LOGI(TAG, "camera stopped (frames=%u drops=%u)", s_frames.load(), s_drops.load());
    xSemaphoreGive(s_task_exited_sem);
    // Self-deletion requires an additional internal-RAM cleanup task.
    vTaskSuspend(nullptr);
}

bool configure_format(int fd)
{
    struct v4l2_format fmt = {};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT failed: errno=%d", errno);
        return false;
    }
    ESP_LOGI(TAG, "current format: %c%c%c%c %ux%u stride=%u size=%u",
             (fmt.fmt.pix.pixelformat >> 0) & 0xFF, (fmt.fmt.pix.pixelformat >> 8) & 0xFF,
             (fmt.fmt.pix.pixelformat >> 16) & 0xFF, (fmt.fmt.pix.pixelformat >> 24) & 0xFF,
             fmt.fmt.pix.width, fmt.fmt.pix.height, fmt.fmt.pix.bytesperline, fmt.fmt.pix.sizeimage);

    if (fmt.fmt.pix.width == 0 || fmt.fmt.pix.height == 0) {
        ESP_LOGE(TAG, "invalid reported format");
        return false;
    }

    struct v4l2_format apply = fmt;
    if (ioctl(fd, VIDIOC_S_FMT, &apply) != 0) {
        ESP_LOGW(TAG, "VIDIOC_S_FMT(same) failed: errno=%d", errno);
    } else {
        fmt = apply;
    }

    const auto &pix = fmt.fmt.pix;
    const uint32_t stride = pix.bytesperline != 0 ? pix.bytesperline : pix.width * 2;
    if (pix.width == 0 || pix.width % 2 != 0 || pix.height == 0 || stride < pix.width * 2 ||
            packed_yuv(pix.pixelformat).y < 0) {
        ESP_LOGE(TAG, "Unsupported DVP format: fourcc=0x%08lx %lux%lu stride=%lu",
                 static_cast<unsigned long>(pix.pixelformat), static_cast<unsigned long>(pix.width),
                 static_cast<unsigned long>(pix.height), static_cast<unsigned long>(stride));
        return false;
    }
    s_frame_width = pix.width;
    s_frame_height = pix.height;
    s_frame_stride = stride;
    s_in_fourcc = pix.pixelformat;
    ESP_LOGI(TAG, "Negotiated DVP %ux%u stride=%u", s_frame_width, s_frame_height, s_frame_stride);
    return true;
}

bool request_buffers(int fd)
{
    struct v4l2_requestbuffers req = {};
    req.count = kBufferCount;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS failed: errno=%d", errno);
        return false;
    }
    if (req.count < 2) {
        ESP_LOGE(TAG, "insufficient buffers: %u", req.count);
        return false;
    }

    for (uint32_t i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QUERYBUF(%u) failed: errno=%d", i, errno);
            return false;
        }
        void *start = mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (start == MAP_FAILED) {
            ESP_LOGE(TAG, "mmap(%u) failed: errno=%d", i, errno);
            return false;
        }
        s_buffers.push_back({start, buf.length});
        ESP_LOGI(TAG, "buffer %u: len=%u", i, buf.length);
    }

    for (uint32_t i = 0; i < s_buffers.size(); i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF(%u) failed: errno=%d", i, errno);
            return false;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed: errno=%d", errno);
        return false;
    }
    return true;
}

int open_camera()
{
    const char *paths[] = {"/dev/video2", "/dev/video0", "/dev/video1"};
    for (auto path : paths) {
        int fd = open(path, O_RDWR | O_NONBLOCK);
        if (fd >= 0) {
            /* Set finite 100 ms DQBUF timeout so VIDIOC_DQBUF never blocks portMAX_DELAY. */
            struct timeval tv = {
                .tv_sec = 0,
                .tv_usec = kDqbufTimeoutMs * 1000,
            };
            if (ioctl(fd, VIDIOC_S_DQBUF_TIMEOUT, &tv) != 0) {
                ESP_LOGW(TAG, "Could not set DQBUF timeout for %s: errno=%d", path, errno);
                close(fd);
                continue;
            }
            ESP_LOGI(TAG, "opened %s (dqbuf_timeout=%d ms)", path, kDqbufTimeoutMs);
            return fd;
        }
    }
    ESP_LOGE(TAG, "no camera device node found (errno=%d)", errno);
    return -1;
}

void log_supported_formats(int fd)
{
    struct v4l2_frmsizeenum fse = {};
    fse.pixel_format = V4L2_PIX_FMT_UYVY;
    for (fse.index = 0; fse.index < 16; ++fse.index) {
        if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fse) != 0) {
            break;
        }
        if (fse.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
            ESP_LOGI(TAG, "UYVY size[%u]: %ux%u", fse.index, fse.discrete.width, fse.discrete.height);
        } else {
            ESP_LOGI(TAG, "UYVY size[%u]: stepwise %ux%u..%ux%u", fse.index, fse.stepwise.min_width,
                     fse.stepwise.min_height, fse.stepwise.max_width, fse.stepwise.max_height);
        }
    }
}

} // namespace

void set_orientation(int mode)
{
    s_orientation.store(mode & 3);
    ESP_LOGI(TAG, "orientation set to %d", mode & 3);
}

int orientation()
{
    return s_orientation.load();
}

void set_fullscreen_crop(bool enable)
{
    s_fullscreen_crop.store(enable);
    ESP_LOGI(TAG, "fov mode: %s", enable ? "fullscreen (720x720 -> 360x360)" : "wide (1280x720 1.0x)");
}

bool is_fullscreen_crop()
{
    return s_fullscreen_crop.load();
}

bool is_running()
{
    return s_running.load(std::memory_order_acquire);
}

bool using_hw_ppa()
{
    return s_use_ppa.load() && s_ppa_logged_mode.load();
}

uint32_t frame_count()
{
    return s_frames;
}

uint32_t drop_count()
{
    return s_drops;
}

static bool start_locked()
{
    if (s_running.load(std::memory_order_acquire)) {
        return true;
    }
    if (!stop_capture()) {
        return false;
    }

    if (!init_luts()) {
        return false;
    }

    if (s_mutex == nullptr) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == nullptr) {
            ESP_LOGE(TAG, "failed to create mutex");
            return false;
        }
    }
    if (s_snap_mutex == nullptr) {
        s_snap_mutex = xSemaphoreCreateMutex();
    }
    if (s_snap_done_sem == nullptr) {
        s_snap_done_sem = xSemaphoreCreateBinary();
    }
    if (s_task_exited_sem == nullptr) {
        s_task_exited_sem = xSemaphoreCreateBinary();
        if (s_task_exited_sem == nullptr) {
            return false;
        }
    }

    if (s_latest == nullptr) {
        s_latest = static_cast<uint16_t *>(heap_caps_aligned_alloc(
                       kFrameAlign, kFrameBytes, MALLOC_CAP_SPIRAM));
        s_staging = static_cast<uint16_t *>(heap_caps_aligned_alloc(
                       kFrameAlign, kFrameBytes, MALLOC_CAP_SPIRAM));
        if (s_latest == nullptr || s_staging == nullptr) {
            ESP_LOGE(TAG, "failed to allocate frame buffers");
            heap_caps_free(s_latest);
            heap_caps_free(s_staging);
            s_latest = nullptr;
            s_staging = nullptr;
            return false;
        }
        memset(s_latest, 0, kFrameBytes);
        memset(s_staging, 0, kFrameBytes);
    }

    ESP_LOGI(TAG, "camera start: psram free=%u largest=%u int free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    bool no_first_frame = false;
    bool power_cycle_attempted = false;
#endif
    for (int attempt = 0; attempt < 3; attempt++) {
        /* IMPORTANT: only initialize, never deinit and re-init the board camera here.
           dev_camera_sub_dvp_deinit() calls esp_video_deinit(), which unregisters the
           /dev/videoN VFS entry. esp_vfs_select() in esp-idf walks that table without a lock,
           so unregistering it while any task is inside select() is a use-after-free that
           panics with "Load access fault" (observed right after boot and when opening the
           camera page). The device stays registered for the whole uptime instead. */
        esp_err_t err = ESP_OK;
        [[maybe_unused]] bool initialized_now = false;
        if (!s_board_cam_inited) {
            void *handle = nullptr;
            if (esp_board_manager_get_device_handle("camera", &handle) != ESP_OK || handle == nullptr) {
                err = esp_board_manager_init_device_by_name("camera");
                initialized_now = err == ESP_OK;
            }
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "init camera device failed: %s (attempt %d)", esp_err_to_name(err), attempt + 1);
            s_board_cam_inited = false;
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        s_board_cam_inited = true;
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        if (initialized_now) vTaskDelay(pdMS_TO_TICKS(100));
        if (no_first_frame && !power_cycle_attempted) {
            power_cycle_attempted = true;
            // The previous capture has stopped. Keep the registered VFS device and reset only the sensor rail.
            const auto off = esp_board_device_power_ctrl("camera", false);
            if (off == ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(100));
                const auto on = esp_board_device_power_ctrl("camera", true);
                if (on != ESP_OK) {
                    ESP_LOGE(TAG, "Camera power-on failed: %s", esp_err_to_name(on));
                    return false;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
            } else {
                ESP_LOGW(TAG, "Camera power-off failed: %s", esp_err_to_name(off));
            }
        }
#else
        vTaskDelay(pdMS_TO_TICKS(100));
#endif
        s_fd = open_camera();
        if (s_fd < 0) {
            continue;
        }
        if (attempt == 0) {
            log_supported_formats(s_fd);
        }
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        if (no_first_frame) {
            esp_cam_sensor_format_t current{};
            if (ioctl(s_fd, VIDIOC_G_SENSOR_FMT, &current) != 0) {
                ESP_LOGW(TAG, "SC101IOT query format failed: errno=%d", errno);
                close(s_fd);
                s_fd = -1;
                continue;
            }
            s_recovery_sensor_format = current;
            if (ioctl(s_fd, VIDIOC_S_SENSOR_FMT, &s_recovery_sensor_format) != 0) {
                ESP_LOGW(TAG, "SC101IOT format reload failed: errno=%d", errno);
                close(s_fd);
                s_fd = -1;
                continue;
            }
            ESP_LOGI(TAG, "SC101IOT sensor format reloaded (attempt %d)", attempt + 1);
        }
#endif
        if (!configure_format(s_fd)) {
            close(s_fd);
            s_fd = -1;
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        if (!request_buffers(s_fd)) {
            close_camera();
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        s_frame_dirty = false;
        s_frames = 0;
        s_drops = 0;
        s_ppa_logged_mode = false;
        s_running.store(true, std::memory_order_release);

        /* Pin camera capture + HW PPA SRM DMA dispatch to Core 0 (prio 5) with stack in PSRAM
           so internal SRAM stays completely untouched. */
        BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
                            capture_task, "cam_capture", 6144, nullptr, 5, &s_capture_task, 0,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "failed to create capture task");
            s_running.store(false, std::memory_order_release);
            close_camera();
            break;
        }

        int first_frame_wait = kFirstFrameWaitMs;
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        if (attempt == 0) first_frame_wait = kFirstFrameProbeMs;
#endif
        for (int elapsed_ms = 0; elapsed_ms < first_frame_wait && s_frames.load() == 0; elapsed_ms += 25) {
            vTaskDelay(pdMS_TO_TICKS(25));
        }
        if (s_frames.load() > 0) {
            s_board_cam_inited = true;
            ESP_LOGI(TAG, "camera started: %ux%u -> %dx%d %s path=%s (attempt %d)",
                     s_frame_width, s_frame_height, kOutWidth, kOutHeight,
                     s_fullscreen_crop.load() ? "fullscreen" : "wide",
                     using_hw_ppa() ? "HW_PPA" : "CPU_LUT", attempt + 1);
            return true;
        }

        ESP_LOGW(TAG, "no frame after start, retrying (attempt %d)", attempt + 1);
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        no_first_frame = true;
#endif
        if (!stop_capture()) {
            return false;
        }
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        // The first recovery already waits for the sensor rail on both edges.
        if (power_cycle_attempted) vTaskDelay(pdMS_TO_TICKS(250));
#else
        vTaskDelay(pdMS_TO_TICKS(250));
#endif
    }

    ESP_LOGE(TAG, "camera failed to deliver frames");
    return false;
}

bool acquire(Lease lease)
{
    camera_preview::end();
    std::lock_guard lock(s_lifecycle_mutex);
    const uint32_t bit = static_cast<uint32_t>(lease);
    const uint32_t prev = s_leases.load(std::memory_order_acquire);
    if ((prev & bit) != 0 && s_running.load(std::memory_order_acquire)) {
        return true;
    }
    if (!start_locked()) {
        return false;
    }
    const uint32_t next = s_leases.fetch_or(bit, std::memory_order_acq_rel) | bit;
    ESP_LOGI(TAG, "lease acquired: bit=0x%x active=0x%x", (unsigned)bit, (unsigned)next);
    return true;
}

void release(Lease lease)
{
    std::lock_guard lock(s_lifecycle_mutex);
    const uint32_t bit = static_cast<uint32_t>(lease);
    const uint32_t next = s_leases.fetch_and(~bit, std::memory_order_acq_rel) & ~bit;
    ESP_LOGI(TAG, "lease released: bit=0x%x active=0x%x", (unsigned)bit, (unsigned)next);
    if (next == 0) {
        stop_capture();
    }
}

uint32_t active_leases()
{
    return s_leases.load(std::memory_order_acquire);
}

bool has_lease(Lease lease)
{
    return (s_leases.load(std::memory_order_acquire) & static_cast<uint32_t>(lease)) != 0;
}

bool start()
{
    return acquire(Lease::Preview);
}

void stop()
{
    release(Lease::Preview);
}

bool release_stopped_session()
{
    std::lock_guard lock(s_lifecycle_mutex);
    return s_leases.load(std::memory_order_acquire) == 0 &&
           !s_running.load(std::memory_order_acquire) &&
           stop_capture();
}

bool get_frame(uint16_t *dst, int dst_stride)
{
    if (dst == nullptr || s_mutex == nullptr) {
        return false;
    }
    bool copied = false;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_frame_dirty && s_latest != nullptr) {
            if (dst_stride == kOutWidth) {
                memcpy(dst, s_latest, static_cast<size_t>(kOutWidth) * kOutHeight * sizeof(uint16_t));
            } else {
                for (int y = 0; y < kOutHeight; y++) {
                    memcpy(dst + static_cast<size_t>(y) * dst_stride,
                           s_latest + static_cast<size_t>(y) * kOutWidth,
                           kOutWidth * sizeof(uint16_t));
                }
            }
            s_frame_dirty = false;
            copied = true;
        }
        xSemaphoreGive(s_mutex);
    }
    return copied;
}

bool swap_frame(uint16_t **ui_buf, int *y_begin, int *y_end)
{
    if (ui_buf == nullptr || *ui_buf == nullptr || s_mutex == nullptr) {
        return false;
    }
    bool swapped = false;
    if (xSemaphoreTake(s_mutex, 0) == pdTRUE) {
        if (s_frame_dirty && s_latest != nullptr) {
            std::swap(*ui_buf, s_latest);
            if (y_begin != nullptr) *y_begin = s_latest_y_begin;
            if (y_end != nullptr) *y_end = s_latest_y_end;
            s_frame_dirty = false;
            swapped = true;
        }
        xSemaphoreGive(s_mutex);
    }
    return swapped;
}

bool capture_hd_snapshot(uint16_t **out_rgb565, int *out_w, int *out_h, uint32_t timeout_ms)
{
    if (!s_running.load(std::memory_order_acquire) || out_rgb565 == nullptr || out_w == nullptr || out_h == nullptr ||
        s_snap_mutex == nullptr || s_snap_done_sem == nullptr) {
        return false;
    }
    *out_rgb565 = nullptr;
    *out_w = 0;
    *out_h = 0;

    if (xSemaphoreTake(s_snap_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }

    {
        std::lock_guard lock(s_snap_state_mutex);
        if (++s_next_snap_id == 0) {
            s_next_snap_id = 1;
        }
        xSemaphoreTake(s_snap_done_sem, 0);
        s_snap_request_id.store(s_next_snap_id, std::memory_order_release);
    }

    xSemaphoreTake(s_snap_done_sem, pdMS_TO_TICKS(timeout_ms));
    bool ok = false;
    {
        std::lock_guard lock(s_snap_state_mutex);
        s_snap_request_id.store(0, std::memory_order_release);
        if (s_snap_buf != nullptr) {
            *out_rgb565 = s_snap_buf;
            *out_w = s_snap_w;
            *out_h = s_snap_h;
            s_snap_buf = nullptr;
            ok = true;
        }
    }

    xSemaphoreGive(s_snap_mutex);
    return ok;
}

bool capture_jpeg_frame(std::vector<uint8_t> &out_jpeg, int quality, bool hd)
{
    out_jpeg.clear();
    if (!s_running.load(std::memory_order_acquire)) {
        return false;
    }
    if (quality < 35) quality = 35;
    if (quality > 92) quality = 92;

    if (hd) {
        uint16_t *rgb = nullptr;
        int w = 0;
        int h = 0;
        if (!capture_hd_snapshot(&rgb, &w, &h, 600) || rgb == nullptr || w <= 0 || h <= 0) {
            return false;
        }
        uint8_t *jpg = nullptr;
        size_t jpg_sz = 0;
        const bool ok = hw_jpeg::encode_rgb565(rgb, w, h, quality, &jpg, &jpg_sz);
        heap_caps_free(rgb);
        if (!ok || jpg == nullptr || jpg_sz == 0) {
            if (jpg) heap_caps_free(jpg);
            return false;
        }
        out_jpeg.assign(jpg, jpg + jpg_sz);
        heap_caps_free(jpg);
        return true;
    }

    if (s_mutex == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> copy_lock(s_jpeg_buf_mutex);
    if (!s_running.load(std::memory_order_acquire)) return false;
    if (s_jpeg_copy_buf == nullptr) {
        s_jpeg_copy_buf = static_cast<uint16_t *>(heap_caps_aligned_alloc(
            kFrameAlign, kFrameBytes, MALLOC_CAP_SPIRAM));
        if (s_jpeg_copy_buf == nullptr) {
            return false;
        }
    }

    bool copied = false;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(80)) == pdTRUE) {
        if (s_latest != nullptr) {
            memcpy(s_jpeg_copy_buf, s_latest, static_cast<size_t>(kOutWidth) * kOutHeight * sizeof(uint16_t));
            copied = true;
        }
        xSemaphoreGive(s_mutex);
    }
    if (!copied) {
        return false;
    }

    uint8_t *jpg = nullptr;
    size_t jpg_sz = 0;
    const bool ok = hw_jpeg::encode_rgb565(s_jpeg_copy_buf, kOutWidth, kOutHeight, quality, &jpg, &jpg_sz);
    if (!ok || jpg == nullptr || jpg_sz == 0) {
        if (jpg) heap_caps_free(jpg);
        return false;
    }
    out_jpeg.resize(jpg_sz);
    memcpy(out_jpeg.data(), jpg, jpg_sz);
    heap_caps_free(jpg);
    return true;
}

} // namespace camera_capture
