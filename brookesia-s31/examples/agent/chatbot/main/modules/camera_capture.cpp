#include "modules/camera_capture.hpp"
#include "modules/camera_preview.hpp"
#include "modules/camera_zoom_math.hpp"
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
#if __has_include("hal/cam_ll.h")
#include "hal/cam_ll.h"
#define VOCAT_HAS_CAM_LL 1
#else
#define VOCAT_HAS_CAM_LL 0
#endif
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

#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
extern "C" void vocat_dvp_begin_recovery();
extern "C" void vocat_dvp_end_recovery();
#endif

namespace camera_capture {
namespace {

constexpr const char *TAG = "CamCapture";
constexpr int kBufferCount = 2; // 2 V4L2 MMAP + 1 DVP driver backup_buffer = 3 physical buffers (saves 1.84 MB for HD pool)
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
constexpr int kFirstFrameWaitMs = 1000;
// The SC101IOT can stop after zero, one or two frames on a warm reopen.
// Allow a bounded DVP restart before retrying the physical sensor.
constexpr uint32_t kStartupFrames = 3;
constexpr int kFirstFrameProbeMs = 750;
// SC101IOT retains the pointer given to VIDIOC_S_SENSOR_FMT.
esp_cam_sensor_format_t s_recovery_sensor_format{};

struct Sc101iotRegInfo {
    uint8_t reg;
    uint8_t val;
};
static_assert(sizeof(Sc101iotRegInfo) == 2);

// Official Espressif SC101IOT DVP 8-bit 20 MHz XCLK 1280x720 UYVY 15 fps table (37.5 MHz PCLK).
// Loaded via VIDIOC_S_SENSOR_FMT so PCLK drops 25% (50 -> 37.5 MHz) and frame period widens to 66.7 ms
// without modifying Kconfig/sdkconfig defaults.
const Sc101iotRegInfo kSc101iot15fpsRegs[] = {
    {0xf0, 0x30}, {0x01, 0xff}, {0x02, 0xe0}, {0x30, 0x10}, {0x3f, 0x81}, {0xf0, 0x00}, {0x70, 0x6b}, {0x72, 0x30},
    {0x84, 0xb4}, {0x8b, 0x00}, {0x8c, 0x20}, {0x8d, 0x02}, {0x8e, 0xec}, {0x9e, 0x10}, {0xb0, 0xc1}, {0xc8, 0x10},
    {0xc9, 0x10}, {0xc6, 0x00}, {0xe0, 0x0f}, {0xb5, 0xf0}, {0xde, 0x80}, {0xb5, 0xf0}, {0xde, 0x80}, {0xb2, 0x50},
    {0xb3, 0xfc}, {0xb4, 0x40}, {0xb5, 0xc0}, {0xb6, 0x50}, {0xb7, 0xfc}, {0xb8, 0x40}, {0xb9, 0xc0}, {0xba, 0xff},
    {0xbb, 0xcc}, {0xbc, 0xa9}, {0xbd, 0x7d}, {0xc1, 0x77}, {0xf0, 0x01}, {0x70, 0x02}, {0x71, 0x02}, {0x72, 0x50},
    {0x73, 0x02}, {0x74, 0xd2}, {0x75, 0x20}, {0x76, 0x81}, {0x77, 0x8c}, {0x78, 0x81}, {0xf4, 0x01}, {0xf5, 0x00},
    {0xf6, 0x00}, {0xf0, 0x36}, {0x40, 0x03}, {0x41, 0x01}, {0xf0, 0x39}, {0x02, 0x70}, {0xf0, 0x32}, {0x41, 0x00},
    {0x43, 0x01}, {0x48, 0x02}, {0xf0, 0x45}, {0x09, 0x20}, {0xf0, 0x33}, {0x33, 0x10}, {0xf0, 0x30}, {0x38, 0x44},
    {0xf0, 0x39}, {0x07, 0x00}, {0x08, 0x19}, {0x47, 0x00}, {0x48, 0x00}, {0xf0, 0x37}, {0x24, 0x31}, {0xf0, 0x34},
    {0x9f, 0x02}, {0xa6, 0x51}, {0xa7, 0x57}, {0xe8, 0x5f}, {0xa8, 0x50}, {0xa9, 0x50}, {0xe9, 0x50}, {0xf0, 0x33},
    {0xb3, 0x58}, {0xb2, 0x78}, {0xf0, 0x34}, {0x9f, 0x03}, {0xa6, 0x51}, {0xa7, 0x57}, {0xaa, 0x01}, {0xab, 0x28},
    {0xac, 0x01}, {0xad, 0x38}, {0xf0, 0x33}, {0x0a, 0x01}, {0x0b, 0x28}, {0xf0, 0x33}, {0x64, 0x0f}, {0xec, 0x51},
    {0xed, 0x57}, {0x06, 0x58}, {0xe9, 0x58}, {0xeb, 0x68}, {0xf0, 0x33}, {0x64, 0x0f}, {0xf0, 0x36}, {0x70, 0xdf},
    {0xb6, 0x40}, {0xb7, 0x51}, {0xb8, 0x53}, {0xb9, 0x57}, {0xba, 0x5f}, {0xb0, 0x84}, {0xb1, 0x82}, {0xb2, 0x84},
    {0xb3, 0x88}, {0xb4, 0x90}, {0xb5, 0x90}, {0xf0, 0x36}, {0x7e, 0x50}, {0x7f, 0x51}, {0x77, 0x81}, {0x78, 0x86},
    {0x79, 0x89}, {0xf0, 0x36}, {0x70, 0xdf}, {0x9c, 0x51}, {0x9d, 0x57}, {0x90, 0x54}, {0x91, 0x54}, {0x92, 0x56},
    {0xf0, 0x36}, {0xa0, 0x51}, {0xa1, 0x57}, {0x96, 0x33}, {0x97, 0x43}, {0x98, 0x43}, {0xf0, 0x36}, {0x70, 0xdf},
    {0x7c, 0x40}, {0x7d, 0x53}, {0x74, 0xd0}, {0x75, 0xf0}, {0x76, 0xf0}, {0xf0, 0x37}, {0x0f, 0xd5}, {0x7a, 0x40},
    {0x7b, 0x57}, {0x71, 0x09}, {0x72, 0x09}, {0x73, 0x05}, {0xf0, 0x33}, {0x01, 0x44}, {0xf0, 0x36}, {0x37, 0xfb},
    {0xf0, 0x36}, {0x3c, 0x0d}, {0xf0, 0x33}, {0x14, 0x95}, {0xf0, 0x33}, {0x8f, 0x80}, {0xf0, 0x37}, {0x27, 0x14},
    {0x28, 0x03}, {0xf0, 0x36}, {0x37, 0xf4}, {0xf0, 0x33}, {0x01, 0x44}, {0xf0, 0x36}, {0x79, 0x89}, {0xf0, 0x34},
    {0xac, 0x01}, {0xad, 0x40}, {0xf0, 0x33}, {0xeb, 0x70}, {0xf0, 0x34}, {0xa8, 0x50}, {0xa9, 0x50}, {0xf0, 0x33},
    {0xb3, 0x58}, {0xf0, 0x36}, {0x11, 0x80}, {0xf0, 0x36}, {0x41, 0x51}, {0xf0, 0x3f}, {0x03, 0x09}, {0xf0, 0x32},
    {0x0c, 0x06}, {0x0d, 0x82}, {0x0e, 0x02}, {0x0f, 0xee}, {0xf0, 0x36}, {0xea, 0x09}, {0xeb, 0xf5}, {0xec, 0x11},
    {0xed, 0x27}, {0xe9, 0x20}, {0xf0, 0x01}, {0x79, 0x02}, {0xf0, 0x31}, {0x00, 0x00},
};

const esp_cam_sensor_format_t kSc101iot15fpsFormat = {
    .name = "DVP_8bit_20Minput_YUV422_UYVY_1280x720_15fps",
    .format = ESP_CAM_SENSOR_PIXFORMAT_YUV422_UYVY,
    .port = ESP_CAM_SENSOR_DVP,
    .xclk = 20000000,
    .width = 1280,
    .height = 720,
    .regs = kSc101iot15fpsRegs,
    .regs_size = static_cast<int>(sizeof(kSc101iot15fpsRegs) / sizeof(kSc101iot15fpsRegs[0])),
    .fps = 15,
    .isp_info = nullptr,
    .mipi_info = {},
    .reserved = nullptr,
};
#else
constexpr uint32_t kStartupFrames = 1;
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
std::atomic<int> s_lifecycle_busy_count{0};

struct ScopedLifecycleBusy {
    ScopedLifecycleBusy() { s_lifecycle_busy_count.fetch_add(1, std::memory_order_acq_rel); }
    ~ScopedLifecycleBusy() { s_lifecycle_busy_count.fetch_sub(1, std::memory_order_acq_rel); }
};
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
std::atomic<bool> s_stream_ready{false};
std::atomic<uint32_t> s_drops{0};
std::atomic<uint32_t> s_tail_drops{0};
std::atomic<uint32_t> s_phase_drops{0};
int s_last_preview_y_begin = -1;
int s_last_preview_y_end = -1;
int s_clear_preview_bars = 4;
// Hardware PPA SRM client (non-blocking with timeout + automatic CPU LUT fallback)
ppa_client_handle_t s_ppa_srm = nullptr;
SemaphoreHandle_t s_ppa_done_sem = nullptr;
bool s_ppa_pending = false;
// One PPA operation at a time. Retain any caller-owned DMA buffer until the
// completion ISR fires, even if the recorder exits before the preview does.
void *s_ppa_pending_buffer = nullptr;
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
// Session-scoped pre-reserved 1280x720 RGB565 HD snapshot buffer (allocated when camera starts,
// freed when camera stops) so repeated HD photos never fragment PSRAM or fall back to 960x544.
uint16_t *s_hd_snap_pool = nullptr;
size_t s_hd_snap_pool_bytes = 0;
bool s_hd_snap_pool_in_use = false;
bool s_hd_snap_pool_deferred_free = false;

// The capture task owns all stream ioctls. A finite DQBUF timeout lets it observe stop requests.
constexpr int kDqbufTimeoutMs = 100;
constexpr int64_t kStreamingStallUs = 2000000;
bool s_frame_dirty = false;
int s_latest_y_begin = 0;
int s_latest_y_end = kOutHeight;

std::mutex s_record_mutex;
std::atomic<bool> s_record_frames_enabled{false};
TaskHandle_t s_record_consumer = nullptr;
uint8_t *s_record_staging = nullptr;
int s_record_width = 0;
int s_record_height = 0;
bool s_record_fullscreen = false;
int64_t s_record_next_us = 0;
RecordingFrame s_record_frame;

uint32_t s_frame_width = kInWidth;
uint32_t s_frame_height = kInHeight;
uint32_t s_in_fourcc = 0;
uint32_t s_frame_stride = 0;
std::atomic<int> s_orientation{1};          // 0=none 1=mirror_x 2=mirror_y 3=180
std::atomic<bool> s_fullscreen_crop{false}; // false = wide 1.0x (full sensor FOV)
std::atomic<int> s_zoom_milli{1000};        // 1000..3200 (1.0x..3.2x digital zoom)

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
    // 64B AXI bursts match DVP GDMA burst granularity, avoiding worst-case 128B stall on DVP RX FIFO.
    cfg.data_burst_length = PPA_DATA_BURST_LENGTH_64;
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

bool wait_for_ppa(uint32_t timeout_ms, const char *operation, void *transfer_on_timeout = nullptr)
{
    if (xSemaphoreTake(s_ppa_done_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        return true;
    }

    ESP_LOGE(TAG, "PPA %s timed out; stopping capture and retaining DMA buffers", operation);
    s_use_ppa.store(false);
    s_ppa_pending_buffer = transfer_on_timeout;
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
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (ioctl(s_fd, VIDIOC_STREAMOFF, &type) == 0 || errno == EBUSY) {
                break;
            }
            ESP_LOGW(TAG, "VIDIOC_STREAMOFF attempt %d failed: errno=%d", attempt + 1, errno);
            vTaskDelay(pdMS_TO_TICKS(25));
        }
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
        const auto started = xTaskGetTickCount();
        while (eTaskGetState(s_capture_task) != eSuspended) {
            if (xTaskGetTickCount() - started >= pdMS_TO_TICKS(100)) {
                xSemaphoreGive(s_task_exited_sem);
                ESP_LOGW(TAG, "Capture task has not parked yet; deferring cleanup");
                return false;
            }
            vTaskDelay(1);
        }
        vTaskDeleteWithCaps(s_capture_task);
        s_capture_task = nullptr;
    }
    if (s_ppa_pending) {
        // The DVP slot and the PPA destination still belong to the hardware.
        if (xSemaphoreTake(s_ppa_done_sem, pdMS_TO_TICKS(400)) != pdTRUE) {
            return false;
        }
        release_hd_snapshot(static_cast<uint16_t *>(s_ppa_pending_buffer));
        s_ppa_pending_buffer = nullptr;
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

void clear_preview_bars_if_needed(uint16_t *dst, int y_begin, int y_end)
{
    if (s_last_preview_y_begin != y_begin || s_last_preview_y_end != y_end) {
        s_last_preview_y_begin = y_begin;
        s_last_preview_y_end = y_end;
        s_clear_preview_bars = 4;
    }
    if (s_clear_preview_bars > 0) {
        if (y_begin > 0) {
            memset(dst, 0, static_cast<size_t>(y_begin) * kOutWidth * sizeof(uint16_t));
        }
        if (y_end < kOutHeight) {
            memset(dst + static_cast<size_t>(y_end) * kOutWidth, 0,
                   static_cast<size_t>(kOutHeight - y_end) * kOutWidth * sizeof(uint16_t));
        }
        esp_cache_msync(dst, kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        s_clear_preview_bars--;
    }
}

/* Hardware PPA SRM path: UYVY (1280x720 or 640x480) -> RGB565 360x360 in one DMA pass. */
bool convert_frame_ppa(const MappedBuffer &buffer, int in_w, int in_h, bool fullscreen,
                       int orient, float zoom, uint16_t *dst, int *out_y_begin, int *out_y_end)
{
    if (!ensure_ppa_srm()) {
        return false;
    }

    int dst_off_y = 0;
    const auto plan = camera_zoom_math::plan_preview_ppa(in_w, in_h, fullscreen, zoom, &dst_off_y);
    if (!plan.valid || plan.out_w <= 0 || plan.out_h <= 0 ||
        plan.out_w > kOutWidth || dst_off_y + plan.out_off_y + plan.out_h > kOutHeight) {
        return false;
    }
    const int y_begin = dst_off_y + plan.out_off_y;
    const int y_end = y_begin + plan.out_h;
    clear_preview_bars_if_needed(dst, y_begin, y_end);

    ppa_srm_rotation_angle_t rot = PPA_SRM_ROTATION_ANGLE_0;
    bool mx = false, my = false;
    map_orientation_to_ppa(orient, &rot, &mx, &my);

    ppa_srm_oper_config_t cfg = {};
    cfg.in.buffer = buffer.start;
    cfg.in.pic_w = s_frame_stride / 2;
    cfg.in.pic_h = static_cast<uint32_t>(in_h);
    cfg.in.block_w = static_cast<uint32_t>(plan.block_w);
    cfg.in.block_h = static_cast<uint32_t>(plan.block_h);
    cfg.in.block_offset_x = static_cast<uint32_t>(plan.off_x);
    cfg.in.block_offset_y = static_cast<uint32_t>(plan.off_y);
    cfg.in.srm_cm = fourcc_to_ppa_in_cm(s_in_fourcc);
    cfg.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
    cfg.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;

    cfg.out.buffer = dst;
    cfg.out.buffer_size = kFrameBytes;
    cfg.out.pic_w = kOutWidth;
    cfg.out.pic_h = kOutHeight;
    cfg.out.block_offset_x = static_cast<uint32_t>((kOutWidth - plan.out_w) / 2);
    cfg.out.block_offset_y = static_cast<uint32_t>(y_begin);
    cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

    cfg.rotation_angle = rot;
    cfg.scale_x = plan.scale;
    cfg.scale_y = plan.scale;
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

    if (!wait_for_ppa(250, "preview")) {
        return false;
    }

    esp_cache_msync(dst, kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);

    *out_y_begin = y_begin;
    *out_y_end = y_end;
    if (!s_ppa_logged_mode.exchange(true)) {
        ESP_LOGI(TAG, "HW PPA SRM active: %dx%d (crop %dx%d @ %d,%d) -> %dx%d",
                 in_w, in_h, plan.block_w, plan.block_h, plan.off_x, plan.off_y, plan.out_w, plan.out_h);
    }
    return true;
}

void finish_snapshot(uint32_t request_id, uint16_t *buffer, int width, int height)
{
    bool drop_buffer = false;
    {
        std::lock_guard lock(s_snap_state_mutex);
        if (s_snap_request_id.load(std::memory_order_relaxed) != request_id) {
            drop_buffer = true;
        } else {
            s_snap_buf = buffer;
            s_snap_w = (buffer != nullptr) ? width : 0;
            s_snap_h = (buffer != nullptr) ? height : 0;
            s_snap_request_id.store(0, std::memory_order_release);
            xSemaphoreGive(s_snap_done_sem);
        }
    }
    if (drop_buffer) {
        release_hd_snapshot(buffer);
    }
}

void fulfill_hd_snapshot(const MappedBuffer &buffer, int in_w, int in_h, bool fullscreen, int orient,
                         float zoom, uint32_t request_id)
{
    const auto ladder = camera_zoom_math::hd_snapshot_ladder(in_w, in_h, fullscreen);
    uint16_t *out = nullptr;
    int snap_w = 0;
    int snap_h = 0;
    size_t snap_bytes = 0;
    for (const auto &cand : ladder) {
        if (cand.width <= 0 || cand.height <= 0) continue;
        const size_t bytes = ((static_cast<size_t>(cand.width) * cand.height * sizeof(uint16_t)) + kFrameAlign - 1) &
                             ~(kFrameAlign - 1);
        {
            std::lock_guard lock(s_snap_state_mutex);
            if (s_hd_snap_pool != nullptr && !s_hd_snap_pool_in_use && bytes <= s_hd_snap_pool_bytes) {
                s_hd_snap_pool_in_use = true;
                out = s_hd_snap_pool;
            }
        }
        if (out == nullptr) {
            out = static_cast<uint16_t *>(heap_caps_aligned_alloc(kFrameAlign, bytes, MALLOC_CAP_SPIRAM));
        }
        if (out != nullptr) {
            snap_w = cand.width;
            snap_h = cand.height;
            snap_bytes = bytes;
            break;
        }
        ESP_LOGW(TAG, "HD snapshot alloc %dx%d (%u B) failed (psram free=%u largest=%u), trying next step",
                 cand.width, cand.height, static_cast<unsigned>(bytes),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
    }
    if (out == nullptr) {
        finish_snapshot(request_id, nullptr, 0, 0);
        return;
    }

    const auto plan = camera_zoom_math::plan_snapshot_ppa(in_w, in_h, snap_w, snap_h, fullscreen, zoom);
    if (!plan.valid) {
        release_hd_snapshot(out);
        finish_snapshot(request_id, nullptr, 0, 0);
        return;
    }

    bool done_hw = false;
    if (s_frame_stride % 2 == 0 && ensure_ppa_srm()) {
        if (plan.out_w < snap_w || plan.out_h < snap_h) {
            memset(out, 0, snap_bytes);
            esp_cache_msync(out, snap_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        }
        ppa_srm_rotation_angle_t rot = PPA_SRM_ROTATION_ANGLE_0;
        bool mx = false, my = false;
        map_orientation_to_ppa(orient, &rot, &mx, &my);

        ppa_srm_oper_config_t cfg = {};
        cfg.in.buffer = buffer.start;
        cfg.in.pic_w = s_frame_stride / 2;
        cfg.in.pic_h = static_cast<uint32_t>(in_h);
        cfg.in.block_w = static_cast<uint32_t>(plan.block_w);
        cfg.in.block_h = static_cast<uint32_t>(plan.block_h);
        cfg.in.block_offset_x = static_cast<uint32_t>(plan.off_x);
        cfg.in.block_offset_y = static_cast<uint32_t>(plan.off_y);
        cfg.in.srm_cm = fourcc_to_ppa_in_cm(s_in_fourcc);
        cfg.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
        cfg.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;

        cfg.out.buffer = out;
        cfg.out.buffer_size = static_cast<uint32_t>(snap_bytes);
        cfg.out.pic_w = static_cast<uint32_t>(snap_w);
        cfg.out.pic_h = static_cast<uint32_t>(snap_h);
        cfg.out.block_offset_x = static_cast<uint32_t>(plan.out_off_x);
        cfg.out.block_offset_y = static_cast<uint32_t>(plan.out_off_y);
        cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

        cfg.rotation_angle = rot;
        cfg.scale_x = plan.scale;
        cfg.scale_y = plan.scale;
        cfg.mirror_x = mx;
        cfg.mirror_y = my;
        cfg.mode = PPA_TRANS_MODE_NON_BLOCKING;

        xSemaphoreTake(s_ppa_done_sem, 0);
        esp_err_t perr = ppa_do_scale_rotate_mirror(s_ppa_srm, &cfg);
        if (perr == ESP_OK) {
            if (!wait_for_ppa(450, "snapshot", out)) {
                finish_snapshot(request_id, nullptr, 0, 0);
                return;
            }
            esp_cache_msync(out, snap_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            done_hw = true;
        }
    }

    if (s_snap_request_id.load(std::memory_order_acquire) != request_id) {
        release_hd_snapshot(out);
        return;
    }
    if (!done_hw) {
        esp_cache_msync(buffer.start, buffer.length, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        ConvertLuts &lut = *s_luts;
        const auto format = packed_yuv(s_in_fourcc);
        const bool flip_x = (orient == 1) || (orient == 3);
        const bool flip_y = (orient == 2) || (orient == 3);
        const uint8_t *src = static_cast<const uint8_t *>(buffer.start);
        const auto stride = s_frame_stride;
        for (int dy = 0; dy < snap_h; ++dy) {
            const int rel_y = (dy * plan.block_h) / snap_h;
            const int sy = plan.off_y + (flip_y ? (plan.block_h - 1 - rel_y) : rel_y);
            const uint8_t *row = src + static_cast<size_t>(sy) * stride;
            uint16_t *line = out + static_cast<size_t>(dy) * snap_w;
            for (int dx = 0; dx < snap_w; ++dx) {
                const int rel_x = (dx * plan.block_w) / snap_w;
                const int sx = plan.off_x + (flip_x ? (plan.block_w - 1 - rel_x) : rel_x);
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

// Fast LUT-based packed YUV422 -> RGB565 fallback. Recordings need every pixel.
bool convert_frame_cpu(const MappedBuffer &buffer, int in_w, int in_h, bool fullscreen,
                       int orient, float zoom, uint16_t *dst, int *out_y_begin, int *out_y_end)
{
    if (!init_luts()) {
        return false;
    }
    esp_cache_msync(buffer.start, buffer.length, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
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
    static int s_lut_zoom_milli = 1000;
    static int s_lut_begin = 0;
    static int s_lut_end = kOutHeight;
    static int s_clear_bars_remaining = 3;

    const int zoom_milli = static_cast<int>(std::lround(camera_zoom_math::quantize_zoom(zoom) * 1000.0f));
    if (s_lut_in_w != in_w || s_lut_in_h != in_h || s_lut_fullscreen != fullscreen ||
        s_lut_luma != format.y || s_lut_zoom_milli != zoom_milli) {
        auto make_xsample = [format](int sx) -> XSample {
            uint16_t pair_off = static_cast<uint16_t>((sx & ~1) * 2);
            uint16_t y_off = static_cast<uint16_t>(pair_off + format.y + (sx & 1) * 2);
            return {pair_off, y_off};
        };
        const float z = static_cast<float>(zoom_milli) / 1000.0f;

        if (fullscreen) {
            const int base = (in_w < in_h) ? in_w : in_h;
            const int crop = std::max(32, static_cast<int>(static_cast<float>(base) / z));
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
            int fit_h = (in_w >= 1152 && in_h >= 704) ? 220 : ((kOutWidth * in_h) / in_w);
            if (fit_h > kOutHeight) fit_h = kOutHeight;
            if (fit_h < 1) fit_h = 1;
            s_lut_begin = (in_w >= 1152 && in_h >= 704) ? 48 : ((kOutHeight - fit_h) / 2);
            s_lut_end = s_lut_begin + fit_h;
            const int crop_w = std::max(32, static_cast<int>(static_cast<float>(in_w) / z));
            const int crop_h = std::max(32, static_cast<int>(static_cast<float>(in_h) / z));
            const int crop_x0 = (in_w - crop_w) / 2;
            const int crop_y0 = (in_h - crop_h) / 2;
            for (int i = 0; i < kOutWidth; ++i) {
                int sx = crop_x0 + (i * crop_w) / kOutWidth;
                if (sx >= in_w) sx = in_w - 1;
                int sx_f = crop_x0 + crop_w - 1 - (i * crop_w) / kOutWidth;
                if (sx_f < 0) sx_f = 0; else if (sx_f >= in_w) sx_f = in_w - 1;
                lut.x_lut[i] = make_xsample(sx);
                lut.x_lut_flip[i] = make_xsample(sx_f);
            }
            for (int i = s_lut_begin; i < s_lut_end; ++i) {
                int sy = crop_y0 + ((i - s_lut_begin) * crop_h) / fit_h;
                if (sy >= in_h) sy = in_h - 1;
                int sy_f = crop_y0 + crop_h - 1 - ((i - s_lut_begin) * crop_h) / fit_h;
                if (sy_f < 0) sy_f = 0; else if (sy_f >= in_h) sy_f = in_h - 1;
                lut.y_lut[i] = static_cast<int16_t>(sy);
                lut.y_lut_flip[i] = static_cast<int16_t>(sy_f);
            }
        }
        s_lut_in_w = in_w;
        s_lut_in_h = in_h;
        s_lut_fullscreen = fullscreen;
        s_lut_luma = format.y;
        s_lut_zoom_milli = zoom_milli;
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
    return true;
}

// Convert sensor UYVY directly to the recorder's RGB565 input using HW PPA SRM (with CPU LUT fallback)
// so Core 1 HW JPEG encoding runs at 15 FPS with near-zero CPU load.
// When preview_copy != nullptr, derives the preview directly from s_record_staging (zero extra 1.8 MB UYVY read!):
//   - 360x360 square recording + fullscreen preview -> direct memcpy (~0.8 ms)
//   - 640x352 wide recording   + wide preview       -> PPA RGB565 576x352 * 10/16 -> 360x220 (~4 ms)
//   - 640x352 wide recording   + fullscreen preview -> PPA RGB565 320x320 * 18/16 -> 360x360 (~2.5 ms)
bool publish_recording_frame(const MappedBuffer &buffer, int in_w, int in_h, int orient, bool preview_fullscreen,
                             float zoom, int64_t captured_us, uint16_t *preview_copy, int *preview_y_begin, int *preview_y_end)
{
    std::unique_lock lock(s_record_mutex, std::try_to_lock);
    if (!lock.owns_lock() || !s_record_consumer || !s_record_staging) return false;

    const int64_t started = esp_timer_get_time();
    const int width = s_record_width;
    const int height = s_record_height;
    const size_t rec_bytes = ((static_cast<size_t>(width) * height * sizeof(uint16_t)) + kFrameAlign - 1) & ~(kFrameAlign - 1);
    bool copied_preview = false;
    bool done_hw = false;
    const auto plan = camera_zoom_math::plan_record_ppa(in_w, in_h, width, height, s_record_fullscreen, zoom);

    if (plan.valid && s_use_ppa.load(std::memory_order_relaxed) && s_frame_stride % 2 == 0 && ensure_ppa_srm()) {
        if (plan.out_w < width || plan.out_h < height) {
            memset(s_record_staging, 0, rec_bytes);
            esp_cache_msync(s_record_staging, rec_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        }
        ppa_srm_rotation_angle_t rot = PPA_SRM_ROTATION_ANGLE_0;
        bool mx = false, my = false;
        map_orientation_to_ppa(orient, &rot, &mx, &my);

        ppa_srm_oper_config_t cfg = {};
        cfg.in.buffer = buffer.start;
        cfg.in.pic_w = s_frame_stride / 2;
        cfg.in.pic_h = static_cast<uint32_t>(in_h);
        cfg.in.block_w = static_cast<uint32_t>(plan.block_w);
        cfg.in.block_h = static_cast<uint32_t>(plan.block_h);
        cfg.in.block_offset_x = static_cast<uint32_t>(plan.off_x);
        cfg.in.block_offset_y = static_cast<uint32_t>(plan.off_y);
        cfg.in.srm_cm = fourcc_to_ppa_in_cm(s_in_fourcc);
        cfg.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
        cfg.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;

        cfg.out.buffer = s_record_staging;
        cfg.out.buffer_size = static_cast<uint32_t>(rec_bytes);
        cfg.out.pic_w = static_cast<uint32_t>(width);
        cfg.out.pic_h = static_cast<uint32_t>(height);
        cfg.out.block_offset_x = static_cast<uint32_t>(plan.out_off_x);
        cfg.out.block_offset_y = static_cast<uint32_t>(plan.out_off_y);
        cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

        cfg.rotation_angle = rot;
        cfg.scale_x = plan.scale;
        cfg.scale_y = plan.scale;
        cfg.mirror_x = mx;
        cfg.mirror_y = my;
        cfg.rgb_swap = false;
        cfg.byte_swap = false;
        cfg.mode = PPA_TRANS_MODE_NON_BLOCKING;

        xSemaphoreTake(s_ppa_done_sem, 0);
        if (ppa_do_scale_rotate_mirror(s_ppa_srm, &cfg) == ESP_OK) {
            if (!wait_for_ppa(150, "record", s_record_staging)) {
                s_record_staging = nullptr;
                return false;
            }
            // Invalidate CPU cache so HW JPEG's subsequent C2M sync never flushes stale lines.
            esp_cache_msync(s_record_staging, rec_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            done_hw = true;
        }
    }

    if (!s_running.load(std::memory_order_acquire)) {
        return false;
    }

    if (!done_hw) {
        const auto format = packed_yuv(s_in_fourcc);
        if (format.y < 0 || !s_luts) return false;
        int crop_w = plan.valid ? plan.block_w : ((!s_record_fullscreen && in_w >= 1280 && in_h >= 704) ? 1280 : in_w);
        int crop_h = plan.valid ? plan.block_h : in_h;
        if (!plan.valid) {
            if (crop_w * height > crop_h * width) crop_w = crop_h * width / height;
            else crop_h = crop_w * height / width;
            crop_w &= ~1;
        }
        if (crop_w < 2 || crop_h < 2) return false;
        const int left = plan.valid ? plan.off_x : (((in_w - crop_w) / 2) & ~1);
        const int top = plan.valid ? plan.off_y : ((in_h - crop_h) / 2);
        const bool flip_x = orient == 1 || orient == 3;
        const bool flip_y = orient == 2 || orient == 3;

        const size_t band_off = (static_cast<size_t>(top) * static_cast<size_t>(s_frame_stride)) & ~(kFrameAlign - 1);
        const size_t band_end = std::min<size_t>(buffer.length,
            ((static_cast<size_t>(top + crop_h) * static_cast<size_t>(s_frame_stride)) + kFrameAlign - 1) & ~(kFrameAlign - 1));
        if (band_end > band_off) {
            esp_cache_msync(static_cast<uint8_t *>(buffer.start) + band_off,
                            band_end - band_off, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        }

        const ConvertLuts &lut = *s_luts;
        const auto *src = static_cast<const uint8_t *>(buffer.start);
        auto *dst = reinterpret_cast<uint16_t *>(s_record_staging);
        for (int y = 0; y < height; ++y) {
            const int sy = top + (flip_y ? crop_h - 1 - (y * crop_h / height) : (y * crop_h / height));
            const uint8_t *row = src + static_cast<size_t>(sy) * s_frame_stride;
            uint16_t *line = dst + static_cast<size_t>(y) * width;
            for (int x = 0; x < width; ++x) {
                const int sx = left + (flip_x ? crop_w - 1 - (x * crop_w / width) : (x * crop_w / width));
                const uint8_t *pair = row + ((sx & ~1) * 2);
                const int yv = lut.y_tab[pair[format.y + (sx & 1) * 2]] + kClipBias;
                const uint8_t u = pair[format.u];
                const uint8_t v = pair[format.v];
                line[x] = lut.clip_r5[yv + lut.vr_tab[v]] |
                          lut.clip_g6[yv + lut.ug_tab[u] + lut.vg_tab[v]] |
                          lut.clip_b5[yv + lut.ub_tab[u]];
            }
        }
        esp_cache_msync(s_record_staging, rec_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }

    if (preview_copy != nullptr) {
        if (width == kOutWidth && height == kOutHeight && preview_fullscreen) {
            memcpy(preview_copy, s_record_staging, static_cast<size_t>(kOutWidth) * kOutHeight * sizeof(uint16_t));
            if (preview_y_begin) *preview_y_begin = 0;
            if (preview_y_end) *preview_y_end = kOutHeight;
            copied_preview = true;
        } else if (((width == 640 && height == 352) || (width == 800 && height == 448)) &&
                   s_use_ppa.load(std::memory_order_relaxed) && ensure_ppa_srm()) {
            const bool is_800 = (width == 800 && height == 448);
            const int p_block_w = is_800 ? (preview_fullscreen ? 384 : 720) : (preview_fullscreen ? 320 : 576);
            const int p_block_h = is_800 ? (preview_fullscreen ? 384 : 440) : (preview_fullscreen ? 320 : 352);
            const int p_off_x = is_800 ? (preview_fullscreen ? 208 : 40) : (preview_fullscreen ? 160 : 32);
            const int p_off_y = is_800 ? (preview_fullscreen ? 32 : 4) : (preview_fullscreen ? 16 : 0);
            const float p_scale = is_800 ? (preview_fullscreen ? (15.0f / 16.0f) : (8.0f / 16.0f))
                                         : (preview_fullscreen ? (18.0f / 16.0f) : (10.0f / 16.0f));
            const int p_dst_y = preview_fullscreen ? 0 : 48;
            const int p_out_h = preview_fullscreen ? 360 : 220;

            clear_preview_bars_if_needed(preview_copy, p_dst_y, p_dst_y + p_out_h);

            ppa_srm_oper_config_t pcfg = {};
            pcfg.in.buffer = s_record_staging;
            pcfg.in.pic_w = static_cast<uint32_t>(width);
            pcfg.in.pic_h = static_cast<uint32_t>(height);
            pcfg.in.block_w = static_cast<uint32_t>(p_block_w);
            pcfg.in.block_h = static_cast<uint32_t>(p_block_h);
            pcfg.in.block_offset_x = static_cast<uint32_t>(p_off_x);
            pcfg.in.block_offset_y = static_cast<uint32_t>(p_off_y);
            pcfg.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

            pcfg.out.buffer = preview_copy;
            pcfg.out.buffer_size = kFrameBytes;
            pcfg.out.pic_w = kOutWidth;
            pcfg.out.pic_h = kOutHeight;
            pcfg.out.block_offset_x = 0;
            pcfg.out.block_offset_y = static_cast<uint32_t>(p_dst_y);
            pcfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

            pcfg.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
            pcfg.scale_x = p_scale;
            pcfg.scale_y = p_scale;
            pcfg.mirror_x = false;
            pcfg.mirror_y = false;
            pcfg.rgb_swap = false;
            pcfg.byte_swap = false;
            pcfg.mode = PPA_TRANS_MODE_NON_BLOCKING;

            xSemaphoreTake(s_ppa_done_sem, 0);
            if (ppa_do_scale_rotate_mirror(s_ppa_srm, &pcfg) == ESP_OK) {
                // Here staging is the DMA *input*. Do not publish it to the
                // recorder or allow a queued notification to swap it out.
                if (!wait_for_ppa(150, "rec_preview", s_record_staging)) {
                    s_record_staging = nullptr;
                    return false;
                }
                esp_cache_msync(preview_copy, kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
                if (preview_y_begin) *preview_y_begin = p_dst_y;
                if (preview_y_end) *preview_y_end = p_dst_y + p_out_h;
                copied_preview = true;
            }
        }
    }

    s_record_frame = {s_record_frame.sequence + 1, captured_us, esp_timer_get_time() - started};
    xTaskNotifyGive(s_record_consumer);
    return copied_preview;
}

void configure_dvp_hw_stability()
{
#if VOCAT_HAS_CAM_LL
    if (auto *hw = CAM_LL_GET_HW(0); hw != nullptr) {
        // Filter high-frequency VSYNC crosstalk glitches on GPIO8 without affecting real VSYNC pulses,
        // and latch the shadow register into the CAM clock domain.
        cam_ll_enable_vsync_filter(hw, true);
        cam_ll_set_vsync_filter_thres(hw, 4);
        hw->cam_ctrl.cam_update_reg = 1;
    }
#endif
}

// Arm a 4-byte sentinel at the end of the active frame right before VIDIOC_QBUF.
// esp_cam_ctlr_dvp_cam ignores dma_recv_size for non-JPEG frames, so when DVP RX FIFO drops
// 1 byte (green/magenta), 2 bytes (blue U<->V swap), or N bytes, GDMA stops short and leaves
// the sentinel exposed in PSRAM. Real BT.601 UYVY pixels can never produce {V=0x01, Y1=0xFE}.
void arm_dvp_tail_sentinel(const MappedBuffer &buffer)
{
    const size_t frame_bytes = static_cast<size_t>(s_frame_stride) * static_cast<size_t>(s_frame_height);
    if (!buffer.start || frame_bytes < kFrameAlign || frame_bytes > buffer.length) return;
    auto *base = static_cast<uint8_t *>(buffer.start);
    uint8_t *tail = base + frame_bytes - 4;
    tail[0] = 0x01;
    tail[1] = 0xFE;
    tail[2] = 0x01;
    tail[3] = 0xFE;
    const size_t line_off = (frame_bytes - 4) & ~(kFrameAlign - 1);
    if (line_off + kFrameAlign <= buffer.length) {
        esp_cache_msync(base + line_off, kFrameAlign, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
}

bool is_short_dvp_frame(const MappedBuffer &buffer)
{
    const size_t frame_bytes = static_cast<size_t>(s_frame_stride) * static_cast<size_t>(s_frame_height);
    if (!buffer.start || frame_bytes < kFrameAlign || frame_bytes > buffer.length) return false;
    auto *base = static_cast<uint8_t *>(buffer.start);
    const size_t line_off = (frame_bytes - 4) & ~(kFrameAlign - 1);
    if (line_off + kFrameAlign <= buffer.length) {
        esp_cache_msync(base + line_off, kFrameAlign, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    }
    const uint8_t *t = base + frame_bytes - 4;
    // >=2 bytes dropped (includes ALL 2-byte BLUE U<->V swaps and 4B word-aligned short transfers):
    // V=0x01 + Y1=0xFE is physically impossible in valid UYVY (blown-out white always has neutral V~128).
    const bool drop_2plus = (t[2] == 0x01 && t[3] == 0xFE);
    // 1 byte dropped: last byte remains 0xFE while t[1] holds V (~128) instead of adjacent Y0 (~254).
    const bool drop_1 = (t[3] == 0xFE && (t[1] < 220 || t[0] > 200 || t[0] < 56));
    if (drop_2plus || drop_1) {
        const uint32_t cnt = s_tail_drops.fetch_add(1, std::memory_order_relaxed) + 1;
        if (cnt <= 12 || (cnt % 25) == 0) {
            ESP_LOGW(TAG, "Dropped short DVP frame #%u (%s, tail=%02x %02x %02x %02x)",
                     static_cast<unsigned>(cnt), drop_2plus ? ">=2B" : "1B",
                     t[0], t[1], t[2], t[3]);
        }
        return true;
    }
    return false;
}

bool is_zero_corrupt_yuv_frame(const MappedBuffer &buffer)
{
    if (!buffer.start || buffer.length < 4096) return true;
    const size_t probes[3] = {
        (buffer.length / 4) & ~(kFrameAlign - 1),
        (buffer.length / 2) & ~(kFrameAlign - 1),
        ((buffer.length * 3) / 4) & ~(kFrameAlign - 1),
    };
    auto *base = static_cast<uint8_t *>(buffer.start);
    for (size_t off : probes) {
        esp_cache_msync(base + off, kFrameAlign, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        const auto *w = reinterpret_cast<const uint32_t *>(base + off);
        if ((w[0] | w[1] | w[2] | w[3]) != 0) return false;
    }
    return true;
}

// Detect 1-byte UYVY/VYUY DVP phase slip (which swaps Y <-> U/V and flashes neon green/magenta),
// evaluated per row across 6 rows (12%..92% height) x 64 macropixels (~20 us) so even a mid-frame
// or bottom-15% DVP byte slip is caught while keeping zero false positives on colored/gray scenes.
bool is_shifted_uyvy_frame(const MappedBuffer &buffer, int in_w, int in_h)
{
    if (!buffer.start || in_w < 256 || in_h < 64 || s_frame_stride < static_cast<uint32_t>(in_w * 2)) {
        return false;
    }
    if (s_in_fourcc != V4L2_PIX_FMT_UYVY && s_in_fourcc != V4L2_PIX_FMT_VYUY) {
        return false;
    }
    auto *base = static_cast<uint8_t *>(buffer.start);
    constexpr int kRowPcts[] = {6, 14, 22, 30, 38, 46, 54, 62, 70, 78, 86, 94};
    constexpr int kSegPairs = 32; // 128 B = 2 cache lines per segment, 2 segments = 64 pairs/row
    const size_t seg_offs[2] = {
        (static_cast<size_t>(in_w) / 3 * 2) & ~(kFrameAlign - 1),
        (static_cast<size_t>(in_w) * 2 / 3 * 2) & ~(kFrameAlign - 1),
    };

    for (int r = 0; r < static_cast<int>(sizeof(kRowPcts) / sizeof(kRowPcts[0])); ++r) {
        const int y = (in_h * kRowPcts[r]) / 100;
        uint32_t row_epd = 0; // normal: |U - V|; shifted: |Y0 - Y1|
        uint32_t row_opd = 0; // normal: |Y0 - Y1|; shifted: |V - U|
        uint32_t row_ec = 0;  // normal: |U-128|+|V-128|; shifted: |Y0-128|+|Y1-128|
        uint32_t row_oc = 0;  // normal: |Y0-128|+|Y1-128|; shifted: |U-128|+|V-128|

        for (size_t col_off : seg_offs) {
            const size_t off = static_cast<size_t>(y) * s_frame_stride + col_off;
            if (off + kSegPairs * 4 > buffer.length) continue;
            const size_t sync_off = off & ~(kFrameAlign - 1);
            const size_t sync_end = ((off + kSegPairs * 4) + kFrameAlign - 1) & ~(kFrameAlign - 1);
            if (sync_end <= buffer.length) {
                esp_cache_msync(base + sync_off, sync_end - sync_off, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            }
            const uint8_t *p = base + off;
            for (int i = 0; i < kSegPairs; ++i, p += 4) {
                const int b0 = p[0], b1 = p[1], b2 = p[2], b3 = p[3];
                row_epd += static_cast<uint32_t>(b0 > b2 ? (b0 - b2) : (b2 - b0));
                row_opd += static_cast<uint32_t>(b1 > b3 ? (b1 - b3) : (b3 - b1));
                row_ec += static_cast<uint32_t>((b0 > 128 ? (b0 - 128) : (128 - b0)) +
                                                (b2 > 128 ? (b2 - 128) : (128 - b2)));
                row_oc += static_cast<uint32_t>((b1 > 128 ? (b1 - 128) : (128 - b1)) +
                                                (b3 > 128 ? (b3 - 128) : (128 - b3)));
            }
        }

        // Case 1: colorful row shifted -> odd pair diff (|U-V|) dominates even (|Y0-Y1|) AND even is further from 128.
        // Case 2: dark/bright neutral row shifted (neon green/magenta) -> even far from 128 while |b0-b2| tiny and odd near 128.
        const bool row_shifted =
            (row_opd > row_epd * 2 + 128 && row_ec > row_oc) ||
            (row_ec > row_oc * 3 + 768 && row_ec > row_epd * 4 + 768 && row_oc < 64 * 40);
        if (row_shifted) {
            const uint32_t cnt = s_phase_drops.fetch_add(1, std::memory_order_relaxed) + 1;
            if (cnt <= 8 || (cnt % 25) == 0) {
                ESP_LOGW(TAG, "Dropped UYVY phase-shifted frame #%u (row=%d%% epd=%u opd=%u ec=%u oc=%u)",
                         (unsigned)cnt, kRowPcts[r], (unsigned)row_epd, (unsigned)row_opd,
                         (unsigned)row_ec, (unsigned)row_oc);
            }
            return true;
        }
    }
    return false;
}

void convert_frame(const MappedBuffer &buffer, int64_t &next_preview_us)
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
    if ((in_w & 1) || stride < static_cast<size_t>(in_w) * 2) {
        ++s_drops;
        return;
    }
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
        const int64_t msync_t0 = esp_timer_get_time();
        esp_cache_msync(buffer.start, buffer.length, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        const int64_t msync_us = esp_timer_get_time() - msync_t0;
        ESP_LOGI(TAG, "convert geometry: %dx%d stride=%u buffer_len=%u msync_full=%lldus", in_w, in_h, stride,
                 static_cast<unsigned>(buffer.length), static_cast<long long>(msync_us));
    }

    // Reject truncated/byte-dropped DVP frames (1-byte green & 2-byte blue U<->V swaps),
    // zero-filled DMA underrun, or odd-shifted UYVY frames before feeding preview/recorder.
    if (is_short_dvp_frame(buffer) || is_zero_corrupt_yuv_frame(buffer) || is_shifted_uyvy_frame(buffer, in_w, in_h)) {
        s_drops++;
        return;
    }

    const int64_t captured_us = esp_timer_get_time();
    constexpr int64_t kRemotePreviewIntervalUs = 1000000 / 15;
    constexpr int64_t kRecordingPreviewIntervalUs = 1000000 / 15; // Single UYVY read + ~4ms RGB565 preview pass
    const bool recording = s_record_frames_enabled.load(std::memory_order_acquire);
    const bool foreground_preview =
        (s_leases.load(std::memory_order_acquire) & static_cast<uint32_t>(Lease::Preview)) != 0;
    const bool uncapped_preview =
        (foreground_preview || !s_stream_ready.load(std::memory_order_acquire)) && !recording;
    const int64_t preview_interval_us = recording ? kRecordingPreviewIntervalUs : kRemotePreviewIntervalUs;
    const bool publish_preview = uncapped_preview || captured_us >= next_preview_us;
    if (uncapped_preview) {
        next_preview_us = captured_us + kRemotePreviewIntervalUs;
    } else if (publish_preview) {
        next_preview_us = (captured_us - next_preview_us > preview_interval_us ? captured_us : next_preview_us)
                          + preview_interval_us;
    }
    const auto snapshot = s_snap_request_id.load(std::memory_order_acquire);
    if (!publish_preview && !recording && !snapshot) return;

    const bool fullscreen = s_fullscreen_crop.load();
    const int orient = s_orientation.load();
    const float cur_zoom = static_cast<float>(s_zoom_milli.load(std::memory_order_relaxed)) / 1000.0f;

    // Fulfill on-demand HD snapshot before returning buffer to DVP.
    if (snapshot) {
        fulfill_hd_snapshot(buffer, in_w, in_h, fullscreen, orient, cur_zoom, snapshot);
    }
    if (!s_running.load(std::memory_order_acquire)) {
        return;
    }
    bool preview_ready = false;
    int y_begin = 0;
    int y_end = kOutHeight;
    if (recording) {
        // Pace 25 fps native SC101IOT input cleanly to 20 fps (50 ms cadence, 4 of 5 frames)
        // while keeping full pass-through if sensor is running slower than 20 fps.
        constexpr int64_t kRecStepUs = 50000LL;
        bool take_rec = false;
        if (s_record_next_us == 0) {
            s_record_next_us = captured_us + kRecStepUs;
            take_rec = true;
        } else if (captured_us + 12000LL >= s_record_next_us) {
            s_record_next_us = std::max(s_record_next_us + kRecStepUs, captured_us + kRecStepUs - 12000LL);
            take_rec = true;
        }
        if (take_rec) {
            uint16_t *reuse_dst = publish_preview ? s_staging : nullptr;
            preview_ready = publish_recording_frame(buffer, in_w, in_h, orient, fullscreen, cur_zoom, captured_us,
                                                    reuse_dst, &y_begin, &y_end);
            if (!s_running.load(std::memory_order_acquire)) {
                return;
            }
        }
    }
    if (!publish_preview) return;

    if (!preview_ready) {
        const bool ok_ppa = stride % 2 == 0 &&
                            convert_frame_ppa(buffer, in_w, in_h, fullscreen, orient, cur_zoom, s_staging, &y_begin, &y_end);
        if (!s_running.load(std::memory_order_acquire)) {
            return;
        }
        if (!ok_ppa && !convert_frame_cpu(buffer, in_w, in_h, fullscreen, orient, cur_zoom, s_staging, &y_begin, &y_end)) {
            return;
        }
    }

    if (xSemaphoreTake(s_mutex, 0) == pdTRUE) {
        std::swap(s_latest, s_staging);
        s_latest_y_begin = y_begin;
        s_latest_y_end = y_end;
        s_frame_dirty = true;
        s_frames++;
        xSemaphoreGive(s_mutex);
    } else {
        s_drops++;
    }
}

bool recover_stream(bool &buffers_queued)
{
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    // After a failed STREAMON the device is already off. A second
    // STREAMOFF would return INVALID_STATE and block all later retries.
    if (buffers_queued) {
        if (!s_running.load() || ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) return false;
        buffers_queued = false;
        configure_dvp_hw_stability();
        return true;
    }
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT && VOCAT_HAS_CAM_LL
    if (auto *hw = CAM_LL_GET_HW(0)) {
        ESP_LOGW(TAG, "DVP stall frames=%u start=%u vsync=%u overflow=%u", s_frames.load(),
                 static_cast<unsigned>(hw->cam_ctrl1.cam_start),
                 static_cast<unsigned>(hw->lc_dma_int_raw.cam_vsync_int_raw),
                 static_cast<unsigned>(hw->lc_dma_int_raw.cam_overflow_int_raw));
    }
#endif
    ESP_LOGW(TAG, "DVP restart: PSRAM free=%u largest=%u",
             unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    struct BackupScope {
        BackupScope() { vocat_dvp_begin_recovery(); }
        ~BackupScope() { vocat_dvp_end_recovery(); }
    } backup;
#endif
    if (ioctl(s_fd, VIDIOC_STREAMOFF, &type) != 0) {
        ESP_LOGW(TAG, "VIDIOC_STREAMOFF failed during recovery: errno=%d", errno);
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    if (!s_running.load(std::memory_order_acquire)) {
        return false;
    }
    for (size_t i = 0; i < s_buffers.size(); ++i) {
        arm_dvp_tail_sentinel(s_buffers[i]);
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = static_cast<uint32_t>(i);
        if (ioctl(s_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGW(TAG, "VIDIOC_QBUF(%u) failed during recovery: errno=%d", static_cast<unsigned>(i), errno);
        }
    }
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        buffers_queued = true;
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed during recovery: errno=%d", errno);
        return false;
    }
    configure_dvp_hw_stability();
    ESP_LOGI(TAG, "DVP stream restarted");
    return true;
}

void capture_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "capture task started on core %d", xPortGetCoreID());

    int64_t conv_us_acc = 0;
    int64_t next_preview_us = 0;
    uint32_t conv_cnt = 0;
    int64_t last_stats_us = esp_timer_get_time();
    int64_t last_frame_us = last_stats_us;
    uint32_t first_frame = 0;
    bool buffers_queued = false;
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    unsigned fast_restarts = 0;
#endif

    // DQBUF can succeed indefinitely with truncated or corrupt frames.
    // Use the same recovery budget for missing input and missing output.
    // Only run after a failed dequeue or after giving the buffer back.
    const auto recover_if_stalled = [&]() {
        const int64_t gap_us = esp_timer_get_time() - last_frame_us;
        const uint32_t frames = s_frames.load(std::memory_order_relaxed);
        bool stalled = frames != 0 && gap_us >= kStreamingStallUs;
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        const bool primed = s_stream_ready.load(std::memory_order_acquire);
        if (fast_restarts < 2 && gap_us >= (primed ? 800000 : 200000)) {
            ++fast_restarts;
            stalled = true;
        }
#endif
        if (!stalled || !s_running.load(std::memory_order_acquire)) return false;
        ESP_LOGW(TAG, "no valid frame for %lld ms, recovering", static_cast<long long>(gap_us / 1000));
        const bool recovered = recover_stream(buffers_queued);
        first_frame = frames;
        last_frame_us = esp_timer_get_time();
        if (!recovered && s_running.load(std::memory_order_acquire)) {
            if (!s_stream_ready.load()) {
                s_running.store(false, std::memory_order_release);
            } else {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
        }
        return true;
    };

    while (s_running.load(std::memory_order_acquire)) {
        if (s_fd < 0) {
            break;
        }

        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (buffers_queued || ioctl(s_fd, VIDIOC_DQBUF, &buf) != 0) {
            if (!s_running.load(std::memory_order_acquire)) {
                break;
            }
            if (!recover_if_stalled()) {
                vTaskDelay(buffers_queued ? pdMS_TO_TICKS(20) : 1);
            }
            continue;
        }

        if (!s_running.load(std::memory_order_acquire)) {
            break;
        }

        const uint32_t before = s_frames.load(std::memory_order_relaxed);
        if ((buf.flags & V4L2_BUF_FLAG_ERROR) || (buf.bytesused && buf.bytesused < s_frame_stride * s_frame_height)) {
            s_drops++;
        } else if (buf.index < s_buffers.size()) {
            int64_t t0 = esp_timer_get_time();
            convert_frame(s_buffers[buf.index], next_preview_us);
            const uint32_t delivered = s_frames.load(std::memory_order_relaxed) - first_frame;
            if (delivered == kStartupFrames) s_stream_ready.store(true, std::memory_order_release);
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
            if (delivered >= 15) fast_restarts = 0;
#endif
            conv_us_acc += (esp_timer_get_time() - t0);
            conv_cnt++;
        }

        int64_t now_us = esp_timer_get_time();
        if (now_us - last_stats_us >= 2000000) {
            uint32_t avg_us = (conv_cnt > 0) ? static_cast<uint32_t>(conv_us_acc / conv_cnt) : 0;
            ESP_LOGI(TAG, "capture stats: frames=%u drops=%u tail_drops=%u phase_drops=%u conv=%uus path=%s",
                     s_frames.load(), s_drops.load(), s_tail_drops.load(), s_phase_drops.load(), avg_us,
                     using_hw_ppa() ? "HW_PPA" : "CPU_LUT");
            last_stats_us = now_us;
            conv_us_acc = 0;
            conv_cnt = 0;
        }

        if (!s_running.load(std::memory_order_acquire)) {
            break;
        }

        if (buf.index < s_buffers.size()) {
            arm_dvp_tail_sentinel(s_buffers[buf.index]);
        }
        if (ioctl(s_fd, VIDIOC_QBUF, &buf) != 0) {
            if (!s_running.load(std::memory_order_acquire)) {
                break;
            }
            ESP_LOGE(TAG, "VIDIOC_QBUF failed: errno=%d", errno);
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (s_frames.load(std::memory_order_relaxed) != before) {
            last_frame_us = now_us;
        } else {
            recover_if_stalled();
        }
    }

    if (!s_ppa_pending) {
        close_camera();
    }
    if (const uint32_t pending_snap = s_snap_request_id.load(std::memory_order_acquire); pending_snap != 0) {
        finish_snapshot(pending_snap, nullptr, 0, 0);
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
    // esp_cam_ctlr_dvp_cam allocates an extra backup_buffer of frame_bytes on VIDIOC_STREAMON.
    // Requesting 2 V4L2 MMAP buffers yields 3 full physical DVP buffers (plenty for 15 fps SC101IOT
    // where HW PPA takes ~4 ms / 66.7 ms) while keeping 1.84 MiB contiguous PSRAM free for the
    // dedicated 1280x720 HD snapshot pool so photos never degrade to 960x544.
    const uint32_t candidates[1] = {static_cast<uint32_t>(kBufferCount)};
    const int num_candidates = 1;

    auto release_v4l2_buffers = [fd]() {
        cleanup_buffers();
        struct v4l2_requestbuffers rel = {};
        rel.count = 0;
        rel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        rel.memory = V4L2_MEMORY_MMAP;
        ioctl(fd, VIDIOC_REQBUFS, &rel);
    };

    for (int ci = 0; ci < num_candidates; ++ci) {
        const uint32_t target_count = candidates[ci];
        cleanup_buffers();

        struct v4l2_requestbuffers req = {};
        req.count = target_count;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0) {
            ESP_LOGW(TAG, "VIDIOC_REQBUFS(%u) failed: errno=%d (psram free=%u largest=%u)",
                     static_cast<unsigned>(target_count), errno,
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
            continue;
        }
        if (req.count < 2) {
            ESP_LOGE(TAG, "insufficient buffers: %u", req.count);
            release_v4l2_buffers();
            continue;
        }

        bool mapped_ok = true;
        for (uint32_t i = 0; i < req.count; i++) {
            struct v4l2_buffer buf = {};
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buf.memory = V4L2_MEMORY_MMAP;
            buf.index = i;
            if (ioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
                ESP_LOGE(TAG, "VIDIOC_QUERYBUF(%u) failed: errno=%d", i, errno);
                mapped_ok = false;
                break;
            }
            void *start = mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
            if (start == MAP_FAILED) {
                ESP_LOGE(TAG, "mmap(%u) failed: errno=%d", i, errno);
                mapped_ok = false;
                break;
            }
            s_buffers.push_back({start, buf.length});
            ESP_LOGI(TAG, "buffer %u/%u: len=%u", i, req.count, buf.length);
        }
        if (!mapped_ok) {
            release_v4l2_buffers();
            continue;
        }

        bool queued_ok = true;
        for (uint32_t i = 0; i < s_buffers.size(); i++) {
            arm_dvp_tail_sentinel(s_buffers[i]);
            struct v4l2_buffer buf = {};
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            buf.memory = V4L2_MEMORY_MMAP;
            buf.index = i;
            if (ioctl(fd, VIDIOC_QBUF, &buf) != 0) {
                ESP_LOGE(TAG, "VIDIOC_QBUF(%u) failed: errno=%d", i, errno);
                queued_ok = false;
                break;
            }
        }
        if (!queued_ok) {
            release_v4l2_buffers();
            continue;
        }

        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
            ESP_LOGW(TAG, "VIDIOC_STREAMON(count=%u) failed: errno=%d (psram free=%u largest=%u)",
                     static_cast<unsigned>(req.count), errno,
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
            release_v4l2_buffers();
            continue;
        }
        configure_dvp_hw_stability();
        return true;
    }
    return false;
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

float set_zoom(float zoom)
{
    const float q = camera_zoom_math::quantize_zoom(zoom);
    s_zoom_milli.store(static_cast<int>(std::lround(q * 1000.0f)), std::memory_order_relaxed);
    return q;
}

float zoom()
{
    return static_cast<float>(s_zoom_milli.load(std::memory_order_relaxed)) / 1000.0f;
}

bool is_running()
{
    return s_running.load(std::memory_order_acquire);
}

bool is_busy()
{
    return s_running.load(std::memory_order_acquire) ||
           s_lifecycle_busy_count.load(std::memory_order_acquire) > 0 ||
           s_leases.load(std::memory_order_acquire) != 0;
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
        esp_cache_msync(s_latest, kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        esp_cache_msync(s_staging, kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }

    ESP_LOGI(TAG, "camera start: psram free=%u largest=%u int free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    bool startup_stalled = false;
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
        if (startup_stalled && !power_cycle_attempted) {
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
        {
            esp_cam_sensor_format_t current{};
            if (ioctl(s_fd, VIDIOC_G_SENSOR_FMT, &current) == 0) {
                if (startup_stalled) {
                    s_recovery_sensor_format = current;
                    const esp_cam_sensor_format_t *target = &s_recovery_sensor_format;
                    if (ioctl(s_fd, VIDIOC_S_SENSOR_FMT, const_cast<esp_cam_sensor_format_t *>(target)) != 0) {
                        ESP_LOGW(TAG, "SC101IOT sensor format load failed: errno=%d", errno);
                        close(s_fd);
                        s_fd = -1;
                        continue;
                    }
                    ESP_LOGI(TAG, "SC101IOT sensor mode reapplied: %ux%u at %u fps",
                             static_cast<unsigned>(target->width), static_cast<unsigned>(target->height),
                             static_cast<unsigned>(target->fps));
                    vTaskDelay(pdMS_TO_TICKS(20));
                } else if (attempt == 0) {
                    ESP_LOGI(TAG, "Sensor mode %ux%u at %u fps (native)", static_cast<unsigned>(current.width),
                             static_cast<unsigned>(current.height), static_cast<unsigned>(current.fps));
                }
            } else if (startup_stalled) {
                ESP_LOGW(TAG, "SC101IOT query format failed: errno=%d", errno);
                close(s_fd);
                s_fd = -1;
                continue;
            }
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
        {
            const int max_w = static_cast<int>(s_frame_width) & ~15;
            const int max_h = static_cast<int>(s_frame_height) & ~15;
            const size_t hd_bytes = ((static_cast<size_t>(std::max(max_w, 1280)) *
                                      static_cast<size_t>(std::max(max_h, 720)) * sizeof(uint16_t)) +
                                     kFrameAlign - 1) & ~(kFrameAlign - 1);
            std::lock_guard lock(s_snap_state_mutex);
            if (s_hd_snap_pool != nullptr && s_hd_snap_pool_bytes >= hd_bytes) {
                s_hd_snap_pool_deferred_free = false;
            } else if (s_hd_snap_pool == nullptr) {
                const size_t free_now = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (free_now >= hd_bytes + (1536u * 1024u)) {
                    auto *pool = static_cast<uint16_t *>(
                        heap_caps_aligned_alloc(kFrameAlign, hd_bytes, MALLOC_CAP_SPIRAM));
                    if (pool != nullptr) {
                        s_hd_snap_pool = pool;
                        s_hd_snap_pool_bytes = hd_bytes;
                        s_hd_snap_pool_in_use = false;
                        s_hd_snap_pool_deferred_free = false;
                        ESP_LOGI(TAG, "HD snapshot pool reserved: %dx%d (%u B), psram free=%u largest=%u",
                                 max_w, max_h, static_cast<unsigned>(hd_bytes),
                                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
                    }
                }
            }
        }

        s_frame_dirty = false;
        s_frames = 0;
        s_stream_ready.store(false, std::memory_order_relaxed);
        s_drops = 0;
        s_tail_drops = 0;
        s_phase_drops = 0;
        s_last_preview_y_begin = -1;
        s_last_preview_y_end = -1;
        s_clear_preview_bars = 4;
        s_ppa_logged_mode = false;
        while (xSemaphoreTake(s_task_exited_sem, 0) == pdTRUE) {
        }
        s_running.store(true, std::memory_order_release);

        /* Pin camera capture + HW PPA SRM DMA dispatch to Core 0 (prio 6) with stack in PSRAM
           so DVP DQBUF/QBUF is never delayed by background HTTP/cloud tasks while staying below WiFi/BT/Audio. */
        BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
                            capture_task, "cam_capture", 6144, nullptr, 6, &s_capture_task, 0,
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
        const int64_t deadline = esp_timer_get_time() + first_frame_wait * 1000LL;
        while (!s_stream_ready.load() && s_running.load() && esp_timer_get_time() < deadline) {
            vTaskDelay(pdMS_TO_TICKS(25));
        }
        if (s_stream_ready.load() && s_running.load()) {
            s_board_cam_inited = true;
            ESP_LOGI(TAG, "camera started: %ux%u -> %dx%d %s path=%s (attempt %d)",
                     s_frame_width, s_frame_height, kOutWidth, kOutHeight,
                     s_fullscreen_crop.load() ? "fullscreen" : "wide",
                     using_hw_ppa() ? "HW_PPA" : "CPU_LUT", attempt + 1);
            return true;
        }

        ESP_LOGW(TAG, "camera startup stalled (frames=%u attempt=%d)", s_frames.load(), attempt + 1);
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        startup_stalled = true;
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

// Called under s_lifecycle_mutex. A failed stop may still have a live task or DMA.
static void free_stopped_preview_frames()
{
    if (s_capture_task || s_ppa_pending || !s_mutex || xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) return;
    heap_caps_free(s_latest);
    heap_caps_free(s_staging);
    s_latest = s_staging = nullptr;
    s_frame_dirty = false;
    xSemaphoreGive(s_mutex);

    uint16_t *pool_to_free = nullptr;
    {
        std::lock_guard lock(s_snap_state_mutex);
        if (s_hd_snap_pool != nullptr) {
            if (s_hd_snap_pool_in_use) {
                s_hd_snap_pool_deferred_free = true;
            } else {
                pool_to_free = s_hd_snap_pool;
                s_hd_snap_pool = nullptr;
                s_hd_snap_pool_bytes = 0;
                s_hd_snap_pool_deferred_free = false;
            }
        }
    }
    if (pool_to_free != nullptr) {
        heap_caps_free(pool_to_free);
    }
}

bool acquire(Lease lease)
{
    ScopedLifecycleBusy busy;
    camera_preview::end();
    std::lock_guard lock(s_lifecycle_mutex);
    const uint32_t bit = static_cast<uint32_t>(lease);
    const uint32_t prev = s_leases.load(std::memory_order_acquire);
    if ((prev & bit) != 0 && s_running.load(std::memory_order_acquire)) {
        return true;
    }
    if (!start_locked()) {
        if (prev == 0) free_stopped_preview_frames();
        return false;
    }
    const uint32_t next = s_leases.fetch_or(bit, std::memory_order_acq_rel) | bit;
    ESP_LOGI(TAG, "lease acquired: bit=0x%x active=0x%x", (unsigned)bit, (unsigned)next);
    return true;
}

void release(Lease lease)
{
    ScopedLifecycleBusy busy;
    std::lock_guard lock(s_lifecycle_mutex);
    const uint32_t bit = static_cast<uint32_t>(lease);
    const uint32_t previous = s_leases.fetch_and(~bit, std::memory_order_acq_rel);
    if (!(previous & bit)) return;
    const uint32_t next = previous & ~bit;
    ESP_LOGI(TAG, "lease released: bit=0x%x active=0x%x", (unsigned)bit, (unsigned)next);
    if (next == 0 && stop_capture()) free_stopped_preview_frames();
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
    ScopedLifecycleBusy busy;
    std::lock_guard lock(s_lifecycle_mutex);
    if (s_leases.load(std::memory_order_acquire) != 0 ||
            s_running.load(std::memory_order_acquire) || !stop_capture()) return false;
    free_stopped_preview_frames();
    return true;
}

bool get_frame(uint16_t *dst, int dst_stride)
{
    if (dst == nullptr || dst_stride < kOutWidth || s_mutex == nullptr) {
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

bool copy_preview_frame(uint16_t *ui_buf, int *y_begin, int *y_end)
{
    if (!ui_buf || !s_mutex) {
        return false;
    }
    bool swapped = false;
    if (xSemaphoreTake(s_mutex, 0) == pdTRUE) {
        if (s_frame_dirty && s_latest != nullptr) {
            memcpy(ui_buf, s_latest, static_cast<size_t>(kOutWidth) * kOutHeight * sizeof(uint16_t));
            if (y_begin != nullptr) *y_begin = s_latest_y_begin;
            if (y_end != nullptr) *y_end = s_latest_y_end;
            s_frame_dirty = false;
            swapped = true;
        }
        xSemaphoreGive(s_mutex);
    }
    return swapped;
}

bool swap_preview_frame(uint16_t *&ui_buf, int *y_begin, int *y_end)
{
    if (!ui_buf || !s_mutex) {
        return false;
    }
    bool swapped = false;
    if (xSemaphoreTake(s_mutex, 0) == pdTRUE) {
        if (s_frame_dirty && s_latest != nullptr) {
            std::swap(ui_buf, s_latest);
            if (y_begin != nullptr) *y_begin = s_latest_y_begin;
            if (y_end != nullptr) *y_end = s_latest_y_end;
            s_frame_dirty = false;
            swapped = true;
        }
        xSemaphoreGive(s_mutex);
    }
    return swapped;
}

bool start_record_frames(uint8_t *staging, int width, int height, bool fullscreen)
{
    if (!staging || !is_running() || width <= 0 || height <= 0 || width > kInWidth ||
            height > kInHeight || (width & 7) || (height & 7)) return false;
    std::lock_guard lock(s_record_mutex);
    if (s_record_consumer) return false;
    s_record_frame = {};
    s_record_next_us = 0;
    s_record_staging = staging;
    s_record_width = width;
    s_record_height = height;
    s_record_fullscreen = fullscreen;
    s_record_consumer = xTaskGetCurrentTaskHandle();
    s_record_frames_enabled.store(true, std::memory_order_release);
    return true;
}

bool wait_record_frame(uint8_t *&dst, RecordingFrame &frame)
{
    if (!dst || !ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kDqbufTimeoutMs))) return false;
    std::lock_guard lock(s_record_mutex);
    if (!s_record_staging || s_record_frame.sequence == frame.sequence) return false;
    frame = s_record_frame;
    std::swap(dst, s_record_staging);
    return true;
}

uint8_t *stop_record_frames()
{
    std::lock_guard lock(s_record_mutex);
    s_record_frames_enabled.store(false, std::memory_order_release);
    s_record_consumer = nullptr;
    uint8_t *held = s_record_staging;
    s_record_staging = nullptr;
    return held;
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

void suspend_hd_snapshot_pool()
{
    uint16_t *pool_to_free = nullptr;
    {
        std::lock_guard lock(s_snap_state_mutex);
        if (s_hd_snap_pool != nullptr) {
            if (s_hd_snap_pool_in_use) {
                s_hd_snap_pool_deferred_free = true;
            } else {
                pool_to_free = s_hd_snap_pool;
                s_hd_snap_pool = nullptr;
                s_hd_snap_pool_bytes = 0;
                s_hd_snap_pool_deferred_free = false;
            }
        }
    }
    if (pool_to_free != nullptr) {
        heap_caps_free(pool_to_free);
        ESP_LOGI(TAG, "HD snapshot pool suspended for HD recording (psram free=%u largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
    }
}

void resume_hd_snapshot_pool()
{
    if (!s_running.load(std::memory_order_acquire)) return;
    const int max_w = static_cast<int>(s_frame_width) & ~15;
    const int max_h = static_cast<int>(s_frame_height) & ~15;
    const size_t hd_bytes = ((static_cast<size_t>(std::max(max_w, 1280)) *
                              static_cast<size_t>(std::max(max_h, 720)) * sizeof(uint16_t)) +
                             kFrameAlign - 1) & ~(kFrameAlign - 1);
    std::lock_guard lock(s_snap_state_mutex);
    if (s_hd_snap_pool != nullptr && s_hd_snap_pool_bytes >= hd_bytes) {
        s_hd_snap_pool_deferred_free = false;
        return;
    }
    if (s_hd_snap_pool == nullptr) {
        const size_t free_now = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (free_now >= hd_bytes + (1536u * 1024u)) {
            auto *pool = static_cast<uint16_t *>(
                heap_caps_aligned_alloc(kFrameAlign, hd_bytes, MALLOC_CAP_SPIRAM));
            if (pool != nullptr) {
                s_hd_snap_pool = pool;
                s_hd_snap_pool_bytes = hd_bytes;
                s_hd_snap_pool_in_use = false;
                s_hd_snap_pool_deferred_free = false;
                ESP_LOGI(TAG, "HD snapshot pool resumed: %dx%d (%u B), psram free=%u largest=%u",
                         max_w, max_h, static_cast<unsigned>(hd_bytes),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
            }
        }
    }
}

void release_hd_snapshot(uint16_t *buf)
{
    if (buf == nullptr) {
        return;
    }
    bool free_now = true;
    {
        std::lock_guard lock(s_snap_state_mutex);
        if (buf == s_hd_snap_pool) {
            s_hd_snap_pool_in_use = false;
            if (s_hd_snap_pool_deferred_free) {
                s_hd_snap_pool = nullptr;
                s_hd_snap_pool_bytes = 0;
                s_hd_snap_pool_deferred_free = false;
                free_now = true;
            } else {
                free_now = false;
            }
        }
    }
    if (free_now) {
        heap_caps_free(buf);
    }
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
        release_hd_snapshot(rgb);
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
