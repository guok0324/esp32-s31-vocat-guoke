/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <cstring>
#include <mutex>
#include <string>

#include "lvgl.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "private/utils.hpp"
#include "private/detached_task.hpp"
#include "brookesia/hal_adaptor/audio/device.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/audio/voice_frontend.hpp"
#include "modules/display/display.hpp"
#include "modules/ai_agents.hpp"
#include "modules/display/ui/media_decoder.hpp"
#include "modules/camera_capture.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/storage/storage_manager.hpp"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include <atomic>
#include <new>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <sys/stat.h>
#include <utime.h>
#include "src/misc/cache/instance/lv_image_cache.h"
#include "camera.hpp"

using namespace esp_brookesia;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;

static const char *TAG = "ScreenCamera";

namespace {

/* Set to 1 to get a base64 JPEG dump of the page (very chatty, debug only). */
#ifndef CAMERA_DEBUG_DUMP_SHOT
#define CAMERA_DEBUG_DUMP_SHOT 0
#endif

constexpr uint32_t C_BG = watch_ui::C_BG;
constexpr uint32_t C_TEXT = watch_ui::C_TEXT;
constexpr uint32_t C_DIM = watch_ui::C_SUB;
constexpr uint32_t C_BTN = watch_ui::C_SURFACE;

constexpr int kScreenSize = 360;
constexpr int kViewWidth = camera_capture::kOutWidth;   /* 360 */
constexpr int kViewHeight = camera_capture::kOutHeight; /* 360: 1:1, fills the round panel */
constexpr uint32_t kFramePollMs = 10;                   /* Match LV_DEF_REFR_PERIOD=10 for 25 FPS preview */
constexpr uint32_t kNoSignalTicks = 3000 / kFramePollMs;

/* Round-panel safe zone: centre (180,180), glass radius 180. Every control
   below stays cleanly framed along the circular bezel without crowding the preview. */
constexpr int kStatusOffsetY = 18;
constexpr int kStatusMaxWidth = 168;

constexpr int kShutterSize = 64;
constexpr int kShutterX = 148;
constexpr int kShutterY = 282;

constexpr int kSideBtnSize = 48;
constexpr int kAlbumBtnX = 72;
constexpr int kAlbumBtnY = 268;
constexpr int kVideoBtnX = 240;
constexpr int kVideoBtnY = 268;

constexpr int kPhotoW = camera_capture::kOutWidth;
constexpr int kPhotoH = camera_capture::kOutHeight;

lv_timer_t *s_frame_timer = nullptr;
lv_timer_t *s_photo_review_timer = nullptr;
lv_timer_t *s_status_hide_timer = nullptr;
uint16_t *s_view_buffer = nullptr;
std::mutex s_view_buffer_mutex;
lv_image_dsc_t s_frame_dsc = {};

uint32_t s_frames_shown = 0;
uint32_t s_last_capture_count = 0;
uint32_t s_no_signal_ticks = 0;
int s_last_y_begin = -1;
int s_last_y_end = -1;
bool s_is_active = false;
bool s_photo_review = false;
std::atomic<uint32_t> s_preview_generation{0};

std::atomic<bool> s_capture_busy{false};
std::atomic<bool> s_recording{false};
std::atomic<bool> s_record_worker_active{false};
lv_obj_t *s_video_btn = nullptr;
lv_obj_t *s_video_label = nullptr;

int next_video_index()
{
    DIR *dir = opendir(storage::record_dir().c_str());
    if (dir == nullptr) {
        return 1;
    }
    int max_id = 0;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        int id = 0;
        if (sscanf(ent->d_name, "rec_%d", &id) == 1 && id > max_id) {
            max_id = id;
        }
    }
    closedir(dir);
    return max_id + 1;
}

struct AsyncCaptureArgs {
    ScreenCamera *self;
    uint16_t *fallback_preview;
    int fallback_w;
    int fallback_h;
    uint32_t generation;
};

void async_capture_task(void *arg)
{
    auto *args = static_cast<AsyncCaptureArgs *>(arg);
    ScreenCamera *self = args->self;
    uint16_t *fallback_preview = args->fallback_preview;
    const int fallback_w = args->fallback_w;
    const int fallback_h = args->fallback_h;
    const auto generation = args->generation;
    delete args;

    /* Grab a native HD RGB565 frame (720x720 or 1280x720) from the capture loop;
       fall back to the copied preview frame if unavailable. */
    uint16_t *hd_buf = nullptr;
    int enc_w = 0;
    int enc_h = 0;
    const uint16_t *src = nullptr;
    if (generation == s_preview_generation.load() &&
        camera_capture::capture_hd_snapshot(&hd_buf, &enc_w, &enc_h, 600) &&
        hd_buf != nullptr && generation == s_preview_generation.load()) {
        src = hd_buf;
    } else if (fallback_preview != nullptr) {
        src = fallback_preview;
        enc_w = fallback_w;
        enc_h = fallback_h;
    }

    bool saved = false;
    char status_msg[40] = "拍照失败";
    if (src != nullptr) {
        uint8_t *jpg = nullptr;
        size_t jpg_size = 0;
        if (hw_jpeg::encode_rgb565(src, enc_w, enc_h, 85, &jpg, &jpg_size) && jpg != nullptr && jpg_size > 0) {
            std::string path;
            if (storage::save_photo(jpg, jpg_size, path)) {
                snprintf(status_msg, sizeof(status_msg), "已保存 %dx%d", enc_w, enc_h);
                saved = true;
            }
            heap_caps_free(jpg);
        }
    }

    if (hd_buf != nullptr) {
        heap_caps_free(hd_buf);
    }
    if (fallback_preview != nullptr) {
        heap_caps_free(fallback_preview);
    }
    s_capture_busy.store(false);

    std::string msg(status_msg);
    (void)saved;
    Display::get_instance().send_display_task([self, generation, msg]() {
        if (s_is_active && generation == s_preview_generation.load() && self != nullptr) {
            self->show_status(msg.c_str(), 1500);
        }
    });
}

/* Trigger non-blocking HD hardware JPEG capture on Core 0 (PSRAM stack) so LVGL never freezes. */
void on_capture_clicked(lv_event_t *event)
{
    if (!s_is_active || !Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
    if (s_view_buffer == nullptr) {
        return;
    }
    if (s_frames_shown == 0) {
        if (self != nullptr) {
            self->show_status("画面未就绪", 1500);
        }
        return;
    }
    if (s_capture_busy.exchange(true)) {
        return;
    }
    if (self != nullptr) {
        self->show_status("正在保存...", 0);
    }

    /* Copy preview as 64B-aligned fallback in case camera exits mid-capture. */
    uint16_t *fb_copy = static_cast<uint16_t *>(heap_caps_aligned_alloc(
                            camera_capture::kFrameAlign, camera_capture::kFrameBytes, MALLOC_CAP_SPIRAM));
    if (fb_copy != nullptr) {
        memcpy(fb_copy, s_view_buffer, static_cast<size_t>(kPhotoW) * kPhotoH * sizeof(uint16_t));
    }

    auto *args = new (std::nothrow) AsyncCaptureArgs{self, fb_copy, kPhotoW, kPhotoH, s_preview_generation.load()};
    /* Run on Core 0 (prio 5) with PSRAM stack so internal SRAM stays completely free. */
    if (!args || watch_tasks::start_detached(async_capture_task, "cam_save", 8192, args, 5, 0) != pdPASS) {
        delete args;
        if (fb_copy != nullptr) {
            heap_caps_free(fb_copy);
        }
        s_capture_busy.store(false);
        if (self != nullptr) {
            self->show_status("保存任务启动失败", 1500);
        }
    }
}

void update_video_btn_ui(bool recording)
{
    if (s_video_btn != nullptr) {
        lv_obj_set_style_bg_color(s_video_btn, lv_color_hex(recording ? 0xEF4444 : C_BTN), 0);
        lv_obj_set_style_bg_opa(s_video_btn, recording ? 235 : 180, 0);
    }
    if (s_video_label != nullptr) {
        lv_label_set_text(s_video_label, recording ? "停止" : "录像");
    }
}

struct RecordMicContext {
    media_decoder::Mp4Recorder *recorder = nullptr;
    watch_audio::VoiceFrontEnd *frontend = nullptr;
    int64_t start_us = 0;
    std::atomic<bool> stop{false};
    std::atomic<bool> done{false};
};

void record_mic_worker(void *arg)
{
    auto *ctx = static_cast<RecordMicContext *>(arg);
    watch_audio::VoiceFrontEnd::Frame pcm{}; // 20 ms @ 16 kHz mono
    watch_audio::VoiceFrontEnd::Options opt{};
    opt.enable_aec = false; // Core 0 task (ESP32-S31 PIE SIMD AEC only runs on Core 1)
    opt.enable_ns = true;
    opt.enable_agc = true;
    opt.ns_mode = 1;
    opt.log_tag = "CamMic";
    while (!ctx->stop.load(std::memory_order_acquire)) {
        if (!ctx->frontend || !ctx->frontend->read(pcm, opt)) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        const uint32_t pts_ms = static_cast<uint32_t>(
            std::max<int64_t>(0, (esp_timer_get_time() - ctx->start_us) / 1000LL));
        (void)ctx->recorder->write_audio_pcm_16k(pcm.data(), pcm.size(), pts_ms);
    }
    ctx->done.store(true, std::memory_order_release);
    vTaskSuspend(nullptr);
}

void async_record_task(void *arg)
{
    using Agent = esp_brookesia::service::helper::AgentManager;
    auto *self = static_cast<ScreenCamera *>(arg);
    const uint32_t generation = s_preview_generation.load(std::memory_order_relaxed);
    storage::SdAccess sd;
    const int idx = sd ? next_video_index() : 0;
    char path[96];
    snprintf(path, sizeof(path), "%s/rec_%04d.mp4", storage::record_dir().c_str(), idx);
    const std::string partial_path = std::string(path) + ".part";
    const bool square_fov = camera_capture::is_fullscreen_crop();
    // Exact 0.5x HW PPA SRM -> HW JPEG encoding (15 FPS real-time matching SC101IOT 37.5 MHz PCLK):
    //   - Wide 16:9      -> 640x352 (16-aligned YUV420, 6.1x sharper than old 256x144!)
    //   - Fullscreen 1:1 -> 360x360 (1:1 native round-panel resolution)
    const int rec_w = square_fov ? 360 : 640;
    const int rec_h = square_fov ? 360 : 352;
    constexpr int kRecFps = 15;
    const size_t frame_bytes = ((static_cast<size_t>(rec_w) * rec_h * sizeof(uint16_t)) +
                                camera_capture::kFrameAlign - 1) & ~(camera_capture::kFrameAlign - 1);
    auto *frame_buf = sd ? static_cast<uint8_t *>(heap_caps_aligned_alloc(
                              camera_capture::kFrameAlign, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    auto *staging = frame_buf ? static_cast<uint8_t *>(heap_caps_aligned_alloc(
                                   camera_capture::kFrameAlign, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    if (frame_buf && staging) {
        esp_cache_msync(frame_buf, frame_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        esp_cache_msync(staging, frame_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    }
    const bool camera_owned = staging && s_recording.load(std::memory_order_acquire) &&
                              camera_capture::acquire(camera_capture::Lease::Recording);

    /* Suspend XiaoZhi agent cleanly to capture enhanced 16 kHz mono microphone audio into the MP4. */
    bool agent_restore_pending = false;
    bool mic_opened = false;
    std::unique_lock voice_session(watch_audio::voice_session_mutex, std::defer_lock);
    watch_audio::VoiceFrontEnd voice_fe;
    if (camera_owned && voice_session.try_lock() && !watch_intercom::busy()) {
        if (voice_fe.open()) {
            bool agent_ok = true;
            if (Agent::is_running()) {
                const auto st = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
                if (st && !*st) {
                    (void)Agent::call_function_sync(Agent::FunctionId::Suspend);
                    const auto suspended = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
                    if (suspended && *suspended) {
                        agent_restore_pending = true;
                        agent_ok = true;
                    } else if (!esp_brookesia::hal::AudioDevice::get_instance().is_encoder_started()) {
                        agent_restore_pending = false;
                        agent_ok = true;
                        ESP_LOGI(TAG, "XiaoZhi encoder inactive (offline/stopped); recording mic directly");
                    } else {
                        agent_restore_pending = false;
                        agent_ok = false;
                        ESP_LOGW(TAG, "XiaoZhi encoder still active after Suspend; recording video-only");
                    }
                }
            }
            if (agent_ok) {
                mic_opened = true;
            } else {
                voice_fe.close();
            }
        }
    }

    if (!mic_opened && voice_session.owns_lock()) voice_session.unlock();
    media_decoder::Mp4Recorder recorder;
    bool write_ok = camera_owned && recorder.begin(partial_path, rec_w, rec_h, kRecFps, mic_opened,
                                                   media_decoder::Mp4Recorder::VideoCodec::Mjpeg);
    ESP_LOGI(TAG, "Recording setup: camera=%d mic=%d aac=%d", camera_owned, mic_opened, recorder.audio_enabled());
    const int64_t t_start_us = esp_timer_get_time();
    const std::time_t recorded_at = std::time(nullptr);
    const bool subscribed = write_ok && camera_capture::start_record_frames(staging, rec_w, rec_h, square_fov);
    write_ok = subscribed;

    RecordMicContext mic_ctx{};
    TaskHandle_t mic_worker = nullptr;
    if (write_ok && mic_opened && recorder.audio_enabled()) {
        mic_ctx.recorder = &recorder;
        mic_ctx.frontend = &voice_fe;
        mic_ctx.start_us = t_start_us;
        // esp_audio_codec requires ~40 KB stack for AAC encoder; place cleanly in PSRAM.
        if (xTaskCreatePinnedToCoreWithCaps(record_mic_worker, "cam_mic", 40 * 1024, &mic_ctx,
                                            7, &mic_worker, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            mic_worker = nullptr;
            ESP_LOGW(TAG, "Could not start the recording microphone worker; continuing video-only");
        }
    }

    int last_sec = -1;
    uint32_t frames_received = 0;
    int64_t convert_max_us = 0;
    int64_t encode_max_us = 0;
    int64_t mux_max_us = 0;
    camera_capture::RecordingFrame frame;
    while (write_ok && storage::sd_ready() && camera_capture::is_running() &&
            !watch_intercom::foreground_call() && s_recording.load(std::memory_order_acquire)) {
        if (camera_capture::wait_record_frame(frame_buf, frame) && s_recording.load(std::memory_order_acquire)) {
            ++frames_received;
            const uint32_t pts_ms = static_cast<uint32_t>(std::max<int64_t>(0, frame.captured_us - t_start_us) / 1000);
            media_decoder::Mp4Recorder::FrameTimes times;
            write_ok = recorder.write_rgb565_frame(reinterpret_cast<const uint16_t *>(frame_buf),
                                                   frame_bytes, pts_ms, times, 72);
            convert_max_us = std::max(convert_max_us, frame.convert_us);
            encode_max_us = std::max(encode_max_us, times.encode_us);
            mux_max_us = std::max(mux_max_us, times.mux_us);
        }

        const int elapsed_sec = static_cast<int>((esp_timer_get_time() - t_start_us) / 1000000LL);
        if (elapsed_sec != last_sec) {
            last_sec = elapsed_sec;
            char rec_status[48];
            snprintf(rec_status, sizeof(rec_status), "录像 %02d:%02d", elapsed_sec / 60, elapsed_sec % 60);
            watch_alarm::AlarmManager::get_instance().update_activity(
                "cam_rec", "正在录像", std::string(rec_status) + " · rec_" + std::to_string(idx) + ".mp4", -1, 0);
            Display::get_instance().send_display_task([self, generation, msg = std::string(rec_status)]() {
                if (s_is_active && s_recording.load() && generation == s_preview_generation.load() && self) {
                    self->show_status(msg.c_str(), 0);
                }
            });
        }
    }

    const auto capture_ms = std::max<int64_t>(1, (esp_timer_get_time() - t_start_us) / 1000);
    if (subscribed) {
        // The original address may now be frame_buf. Only free what capture returns.
        staging = camera_capture::stop_record_frames();
    }
    if (camera_owned) camera_capture::release(camera_capture::Lease::Recording);
    heap_caps_free(staging);

    if (mic_worker) {
        mic_ctx.stop.store(true, std::memory_order_release);
        for (int i = 0; !mic_ctx.done.load(std::memory_order_acquire) ||
                        eTaskGetState(mic_worker) != eSuspended; ++i) {
            if (i == 60) ESP_LOGW(TAG, "Waiting for recording microphone to release the codec");
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        vTaskDeleteWithCaps(mic_worker);
    }
    if (mic_opened) {
        voice_fe.close();
        mic_opened = false;
    }

    heap_caps_free(frame_buf);
    const uint32_t frames_written = recorder.frames_written();
    const uint32_t audio_pkts = recorder.audio_packets_written();
    bool saved = false;
    size_t final_bytes = 0;
    if (frames_written > 0 && storage::sd_ready() && recorder.finish()) {
        auto capture_time = recorded_at;
        if (!media_decoder::valid_media_time(capture_time)) {
            const auto now = std::time(nullptr);
            if (media_decoder::valid_media_time(now)) {
                capture_time = now - (esp_timer_get_time() - t_start_us) / 1000000;
            }
        }
        if (media_decoder::valid_media_time(capture_time)) {
            const bool stamped = media_decoder::set_mp4_recording_time(partial_path.c_str(), capture_time);
            const struct utimbuf times{capture_time, capture_time};
            const bool file_time = utime(partial_path.c_str(), &times) == 0;
            ESP_LOGI(TAG, "Recording date epoch=%lld header=%d file=%d",
                     static_cast<long long>(capture_time), stamped, file_time);
        }
        struct stat st{};
        if (storage::publish_new_file(partial_path, path, 0) == storage::PublishResult::Saved) {
            saved = true;
            Display::get_instance().refresh_storage_screens(true);
            if (stat(path, &st) == 0 && st.st_size > 0) {
                final_bytes = static_cast<size_t>(st.st_size);
            }
        }
    } else {
        recorder.abort();
    }
    for (int attempt = 0; agent_restore_pending && Agent::is_running() && attempt < 3; ++attempt) {
        (void)Agent::call_function_sync(Agent::FunctionId::Resume);
        const auto suspended = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
        if (suspended && !*suspended) {
            ESP_LOGI(TAG, "XiaoZhi resumed after recording");
            break;
        }
        if (attempt == 2) {
            ESP_LOGW(TAG, "XiaoZhi recorder did not resume after recording");
        } else {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }

    if (voice_session.owns_lock()) voice_session.unlock();
    watch_alarm::AlarmManager::get_instance().finish_activity("cam_rec");

    char done_msg[64] = "录像保存失败";
    if (saved) {
        const double mb = static_cast<double>(final_bytes) / (1024.0 * 1024.0);
        snprintf(done_msg, sizeof(done_msg), "已存 rec_%04d.mp4 (%.1fMB)", idx, mb);
        const double real_fps = static_cast<double>(frames_written) * 1000.0 / static_cast<double>(capture_ms);
        ESP_LOGI(TAG, "Saved %s: %u/%u/%u video frames (%.1f fps), %u AAC packets, %u bytes, %lld ms, max us PPA=%lld JPEG=%lld MP4=%lld",
                 path, (unsigned)frames_written, (unsigned)frames_received, (unsigned)frame.sequence, real_fps,
                 (unsigned)audio_pkts, (unsigned)final_bytes, (long long)capture_ms,
                 (long long)convert_max_us, (long long)encode_max_us, (long long)mux_max_us);
        if (audio_pkts == 0) {
            watch_alarm::AlarmManager::get_instance().push_notification("录像已保存", "这段录像没有录到声音", "相机");
        }
    } else {
        ESP_LOGW(TAG, "Recording not saved: video=%u AAC=%u ready=%d", (unsigned)frames_written,
                 (unsigned)audio_pkts, storage::sd_ready());
        watch_alarm::AlarmManager::get_instance().push_notification(
            "录像保存失败", "请检查麦克风与 SD 卡后重试", "相机");
    }

    s_recording.store(false, std::memory_order_release);
    s_record_worker_active.store(false, std::memory_order_release);
    Display::get_instance().send_display_task([self, generation, msg = std::string(done_msg)]() {
        if (!s_record_worker_active.load()) {
            update_video_btn_ui(false);
            if (s_is_active && generation == s_preview_generation.load() && self) {
                self->show_status(msg.c_str(), 1800);
            }
        }
    });
}

void stop_recording_if_active()
{
    if (s_recording.exchange(false, std::memory_order_acq_rel)) {
        update_video_btn_ui(false);
    }
}

void on_video_clicked(lv_event_t *event)
{
    if (!s_is_active || !Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
    if (s_recording.load(std::memory_order_acquire)) {
        stop_recording_if_active();
        if (self != nullptr) {
            self->show_status("正在保存录像...", 0);
        }
        return;
    }
    if (s_record_worker_active.load(std::memory_order_acquire)) {
        return;
    }
    if (!storage::sd_ready()) {
        if (self != nullptr) {
            self->show_status("录像需要SD卡", 1500);
        }
        return;
    }
    if (s_frames_shown == 0) {
        if (self != nullptr) {
            self->show_status("画面未就绪", 1200);
        }
        return;
    }
    s_record_worker_active.store(true, std::memory_order_release);
    s_recording.store(true, std::memory_order_release);
    update_video_btn_ui(true);
    // Pin to Core 1 (prio 9) with 48 KB PSRAM stack so OpenH264 SW encoder gets real-time slices.
    if (watch_tasks::start_detached(async_record_task, "cam_rec", 48 * 1024, self, 9, 1) != pdPASS) {
        s_recording.store(false, std::memory_order_release);
        s_record_worker_active.store(false, std::memory_order_release);
        update_video_btn_ui(false);
        if (self != nullptr) {
            self->show_status("录像启动失败", 1500);
        }
    }
}

} // namespace

ScreenCamera::ScreenCamera():
    StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera))
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    init_screen_ = lv_screen_active();
    build_ui();
}

ScreenCamera::~ScreenCamera()
{
    release_preview();
    destroy_ui();
}

void ScreenCamera::show_status(const char *text, uint32_t auto_hide_ms)
{
    if (status_ == nullptr) {
        return;
    }
    if (s_status_hide_timer != nullptr) {
        lv_timer_delete(s_status_hide_timer);
        s_status_hide_timer = nullptr;
    }
    if (text == nullptr || text[0] == '\0') {
        lv_obj_add_flag(status_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_label_set_text(status_, text);
    lv_obj_align(status_, LV_ALIGN_TOP_MID, 0, kStatusOffsetY);
    lv_obj_remove_flag(status_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(status_);
    if (auto_hide_ms > 0) {
        s_status_hide_timer = lv_timer_create([](lv_timer_t *timer) {
            s_status_hide_timer = nullptr;
            auto *self = static_cast<ScreenCamera *>(lv_timer_get_user_data(timer));
            if (self != nullptr && self->status_ != nullptr) {
                lv_obj_add_flag(self->status_, LV_OBJ_FLAG_HIDDEN);
            }
        }, auto_hide_ms, this);
        if (s_status_hide_timer) lv_timer_set_repeat_count(s_status_hide_timer, 1);
    }
}

void ScreenCamera::release_preview()
{
    s_is_active = false;
    s_photo_review = false;
    if (s_photo_review_timer) {
        lv_timer_delete(s_photo_review_timer);
        s_photo_review_timer = nullptr;
    }
    s_preview_generation.fetch_add(1, std::memory_order_relaxed);
    stop_recording_if_active();
    if (s_frame_timer != nullptr) {
        lv_timer_delete(s_frame_timer);
        s_frame_timer = nullptr;
    }
    if (s_status_hide_timer != nullptr) {
        lv_timer_delete(s_status_hide_timer);
        s_status_hide_timer = nullptr;
    }
    camera_capture::stop();
    if (image_ != nullptr) {
        lv_image_set_src(image_, nullptr);
    }
    lv_image_cache_drop(&s_frame_dsc);
    s_frame_dsc.data = nullptr;
    std::lock_guard lock(s_view_buffer_mutex);
    if (s_view_buffer != nullptr) {
        heap_caps_free(s_view_buffer);
        s_view_buffer = nullptr;
    }
}

void ScreenCamera::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, kScreenSize, kScreenSize);
    lv_obj_set_style_bg_color(root_, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    /* Keep the display buffer separate from the camera's DMA pool. */
    std::lock_guard lock(s_view_buffer_mutex);
    if (s_view_buffer == nullptr) {
        s_view_buffer = static_cast<uint16_t *>(heap_caps_aligned_alloc(
                            camera_capture::kFrameAlign, camera_capture::kFrameBytes, MALLOC_CAP_SPIRAM));
        if (s_view_buffer == nullptr) {
            ESP_LOGE(TAG, "failed to allocate view buffer");
            return;
        }
    }
    memset(s_view_buffer, 0, camera_capture::kFrameBytes);
    esp_cache_msync(s_view_buffer, camera_capture::kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    s_frame_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_frame_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_frame_dsc.header.w = kViewWidth;
    s_frame_dsc.header.h = kViewHeight;
    s_frame_dsc.header.stride = kViewWidth * 2;
    s_frame_dsc.data_size = static_cast<uint32_t>(kViewWidth) * kViewHeight * 2;
    s_frame_dsc.data = reinterpret_cast<const uint8_t *>(s_view_buffer);

    image_ = lv_image_create(root_);
    lv_image_set_src(image_, &s_frame_dsc);
    lv_obj_set_size(image_, kViewWidth, kViewHeight);
    lv_image_set_scale(image_, 256);
    lv_obj_set_pos(image_, 0, 0);
    lv_obj_add_flag(image_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(image_, LV_OBJ_FLAG_SCROLLABLE);
    static lv_point_t s_press_pt = {0, 0};
    lv_obj_add_event_cb(image_, [](lv_event_t *event) {
        lv_indev_t *indev = lv_event_get_indev(event);
        if (indev != nullptr) {
            lv_indev_get_point(indev, &s_press_pt);
        }
    }, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(image_, [](lv_event_t *event) {
        if (!s_is_active || !Display::get_instance().is_click_allowed()) {
            return;
        }
        /* Ignore drags/swipes (e.g. swipe right to exit Camera) so they never
           accidentally toggle the FOV mode. */
        lv_indev_t *indev = lv_event_get_indev(event);
        if (indev != nullptr) {
            lv_point_t rel = {0, 0};
            lv_indev_get_point(indev, &rel);
            int dx = rel.x - s_press_pt.x;
            int dy = rel.y - s_press_pt.y;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            if (dx > 16 || dy > 16) {
                return;
            }
        }
        auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
        const bool fullscreen = !camera_capture::is_fullscreen_crop();
        camera_capture::set_fullscreen_crop(fullscreen);
        s_last_y_begin = -1;
        s_last_y_end = -1;
        if (self != nullptr) {
            self->show_status(fullscreen ? "视野: 全屏满圆" : "视野: 原生广角", 1200);
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    auto style_round_btn = [](lv_obj_t *btn, int size, int x, int y) {
        lv_obj_set_pos(btn, x, y);
        lv_obj_set_size(btn, size, size);
        lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(watch_ui::theme().surface), 0);
        lv_obj_set_style_bg_opa(btn, 215, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    };

    lv_obj_t *album_btn = lv_button_create(root_);
    style_round_btn(album_btn, kSideBtnSize, kAlbumBtnX, kAlbumBtnY);
    lv_obj_add_event_cb(album_btn, [](lv_event_t *event) {
        auto &display = Display::get_instance();
        if (!s_is_active || !display.is_click_allowed()) return;
        if (s_recording.load(std::memory_order_acquire) || s_record_worker_active.load(std::memory_order_acquire)) {
            display.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlbum));
        } else {
            display.reveal_from(static_cast<lv_obj_t *>(lv_event_get_current_target(event)), [&display] {
                display.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlbum));
            }, 105);
        }
    }, LV_EVENT_CLICKED, this);
    lv_obj_t *album_label = lv_label_create(album_btn);
    lv_label_set_text(album_label, WI_ALBUM);
    lv_obj_set_style_text_font(album_label, &font_icons, 0);
    lv_obj_set_style_text_color(album_label, lv_color_hex(C_TEXT), 0);
    lv_obj_center(album_label);

    lv_obj_t *shutter = lv_button_create(root_);
    lv_obj_set_pos(shutter, kShutterX, kShutterY);
    lv_obj_set_size(shutter, kShutterSize, kShutterSize);
    lv_obj_set_style_radius(shutter, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(shutter, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(shutter, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(shutter, lv_color_hex(0xCCCCCC), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(shutter, 3, 0);
    lv_obj_set_style_border_color(shutter, lv_color_hex(0x404040), 0);
    lv_obj_set_style_border_opa(shutter, 200, 0);
    lv_obj_set_style_shadow_width(shutter, 0, 0);
    lv_obj_remove_flag(shutter, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(shutter, on_capture_clicked, LV_EVENT_CLICKED, this);

    lv_obj_t *video_btn = lv_button_create(root_);
    style_round_btn(video_btn, kSideBtnSize, kVideoBtnX, kVideoBtnY);
    lv_obj_set_ext_click_area(video_btn, 10);
    lv_obj_add_event_cb(video_btn, on_video_clicked, LV_EVENT_CLICKED, this);
    lv_obj_t *video_label = lv_label_create(video_btn);
    lv_label_set_text(video_label, "录像");
    lv_obj_set_style_text_font(video_label, &font_ui_14, 0);
    lv_obj_set_style_text_color(video_label, lv_color_hex(C_TEXT), 0);
    lv_obj_center(video_label);
    s_video_btn = video_btn;
    s_video_label = video_label;
    capture_controls_ = {album_btn, shutter, video_btn};

    status_ = lv_label_create(root_);
    lv_label_set_text(status_, "");
    lv_label_set_long_mode(status_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_max_width(status_, kStatusMaxWidth, 0);
    lv_obj_set_style_text_align(status_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_font(status_, &font_ui_14, 0);
    lv_obj_set_style_bg_color(status_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(status_, 170, 0);
    lv_obj_set_style_radius(status_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(status_, 12, 0);
    lv_obj_set_style_pad_ver(status_, 4, 0);
    lv_obj_align(status_, LV_ALIGN_TOP_MID, 0, kStatusOffsetY);
    lv_obj_add_flag(status_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(status_, LV_OBJ_FLAG_CLICKABLE);
}

void ScreenCamera::destroy_ui()
{
    if (root_ != nullptr) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    image_ = nullptr;
    status_ = nullptr;
    title_ = nullptr;
    s_video_btn = nullptr;
    s_video_label = nullptr;
}

void ScreenCamera::on_frame_timer(lv_timer_t *timer)
{
    if (watch_intercom::foreground_call()) return;
    auto *self = static_cast<ScreenCamera *>(lv_timer_get_user_data(timer));
    if (!s_is_active || s_photo_review || self == nullptr || self->image_ == nullptr || s_view_buffer == nullptr) {
        return;
    }

    const uint32_t cap = camera_capture::frame_count();
    if ((s_frames_shown > 0) && (cap == s_last_capture_count)) {
        if (++s_no_signal_ticks == kNoSignalTicks) {
            BROOKESIA_LOGW("no new frame for %1% ms", (unsigned)(kNoSignalTicks * kFramePollMs));
            self->show_status("摄像头无信号", 0);
        }
        return;
    }

    int y_begin = 0;
    int y_end = kViewHeight;
    bool swapped = false;
    {
        std::unique_lock lock(s_view_buffer_mutex, std::try_to_lock);
        if (lock.owns_lock()) {
            swapped = camera_capture::swap_preview_frame(s_view_buffer, &y_begin, &y_end);
        }
    }
    if (!swapped) {
        if ((s_frames_shown == 0) && (++s_no_signal_ticks == kNoSignalTicks)) {
            BROOKESIA_LOGW("camera produced no frame during startup");
            self->show_status("摄像头无信号", 0);
        }
        return;
    }

    s_frame_dsc.data = reinterpret_cast<const uint8_t *>(s_view_buffer);
    lv_image_cache_drop(&s_frame_dsc);
    s_last_capture_count = cap;
    s_no_signal_ticks = 0;
    s_frames_shown++;

    if (s_frames_shown == 1) {
        BROOKESIA_LOGI("first frame shown (capture frames=%1%)", cap);
        self->show_status(nullptr, 0);
    } else if ((s_frames_shown % 50) == 0) {
        BROOKESIA_LOGI("shown=%1% capture=%2% drop=%3%", s_frames_shown, cap,
                       camera_capture::drop_count());
    }

    /* Partial invalidation in wide mode skips top/bottom letterbox bars (~25% less flush).
       On FOV change or first frame, invalidate the whole image once to refresh bars. */
    if ((s_last_y_begin == y_begin) && (s_last_y_end == y_end) &&
            (y_begin > 0 || y_end < kViewHeight)) {
        lv_area_t dirty = {
            0,
            static_cast<int32_t>(y_begin),
            static_cast<int32_t>(kViewWidth - 1),
            static_cast<int32_t>(y_end - 1),
        };
        lv_obj_invalidate_area(self->image_, &dirty);
    } else {
        s_last_y_begin = y_begin;
        s_last_y_end = y_end;
        lv_obj_invalidate(self->image_);
    }

#if CAMERA_DEBUG_DUMP_SHOT
    if (s_frames_shown == 100) {
        dump_screen_jpeg("SHOTC");
    }
#endif
}

bool ScreenCamera::on_enter(const std::string &from_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Entering '%1%' from '%2%' with action '%3%' (psram free=%4%)", get_name(), from_state,
                   action, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    if (root_ == nullptr || image_ == nullptr || s_view_buffer == nullptr) {
        BROOKESIA_LOGE("camera page is not ready (root=%1% image=%2% buffer=%3%)", root_ != nullptr,
                       image_ != nullptr, s_view_buffer != nullptr);
        return true;
    }

    const bool already_streaming = from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album) &&
                                   camera_capture::has_lease(camera_capture::Lease::Preview) &&
                                   camera_capture::is_running();
    if (from_state != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album)) {
        ai_agents_camera_pause_audio();
    }
    if (!already_streaming) {
        std::lock_guard lock(s_view_buffer_mutex);
        memset(s_view_buffer, 0, camera_capture::kFrameBytes);
        esp_cache_msync(s_view_buffer, camera_capture::kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
    s_frame_dsc.data = reinterpret_cast<const uint8_t *>(s_view_buffer);
    lv_image_set_src(image_, &s_frame_dsc);
    lv_obj_invalidate(image_);

    lv_screen_load(root_);

    auto &display = Display::get_instance();
    BROOKESIA_CHECK_FALSE_RETURN(
        display.set_active_source_role(Display::DrawSource::Lvgl), false,
        "Failed to activate LVGL display source for Camera"
    );

    s_is_active = true;
    s_frames_shown = already_streaming ? 1 : 0;
    s_last_capture_count = 0;
    s_no_signal_ticks = 0;
    s_last_y_begin = -1;
    s_last_y_end = -1;
    show_status(already_streaming ? nullptr : "正在打开摄像头...", 0);

    const auto generation = s_preview_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!display.send_camera_task([this, generation]() {
            if (generation != s_preview_generation.load(std::memory_order_relaxed)) {
                return;
            }
            const bool started = camera_capture::start();
            Display::get_instance().send_display_task([this, generation, started]() {
                if (!s_is_active || generation != s_preview_generation.load(std::memory_order_relaxed)) {
                    return;
                }
                if (!started) {
                    show_status("摄像头不可用", 0);
                } else if (s_frame_timer == nullptr) {
                    s_frame_timer = lv_timer_create(on_frame_timer, kFramePollMs, this);
                    if (!s_frame_timer) {
                        show_status("摄像头不可用", 0);
                        if (!Display::get_instance().send_camera_task([generation] {
                                if (generation == s_preview_generation.load()) camera_capture::stop();
                            })) camera_capture::stop();
                    }
                }
            });
        })) {
        show_status("摄像头不可用", 0);
    }
    return true;
}

void ScreenCamera::show_captured_photo(const uint16_t *pixels)
{
    if (!s_is_active || !s_view_buffer || !pixels || !image_) return;
    s_photo_review = true;
    if (s_frame_timer) lv_timer_pause(s_frame_timer);
    {
        std::lock_guard lock(s_view_buffer_mutex);
        memcpy(s_view_buffer, pixels, camera_capture::kFrameBytes);
        esp_cache_msync(s_view_buffer, camera_capture::kFrameBytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
    lv_obj_invalidate(image_);
    show_status(nullptr, 0);
    auto &display = Display::get_instance();
    const auto generation = s_preview_generation.load();
    display.send_camera_task([generation] {
        if (generation == s_preview_generation.load()) camera_capture::stop();
    });
    if (s_photo_review_timer) lv_timer_delete(s_photo_review_timer);
    s_photo_review_timer = lv_timer_create([](lv_timer_t *) {
        s_photo_review_timer = nullptr;
        std::string active, error;
        Display::get_instance().open_app("emote", active, error, true);
    }, 1000, nullptr);
    if (s_photo_review_timer) lv_timer_set_repeat_count(s_photo_review_timer, 1);
    else {
        std::string active, error;
        display.open_app("emote", active, error, true);
    }
}

bool ScreenCamera::on_exit(const std::string &to_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Exiting '%1%' to '%2%' with action '%3%'", get_name(), to_state, action);

    s_is_active = false;
    s_photo_review = false;
    if (s_photo_review_timer) {
        lv_timer_delete(s_photo_review_timer);
        s_photo_review_timer = nullptr;
    }
    const auto generation = s_preview_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    stop_recording_if_active();
    if (s_frame_timer != nullptr) {
        lv_timer_delete(s_frame_timer);
        s_frame_timer = nullptr;
    }
    if (s_status_hide_timer != nullptr) {
        lv_timer_delete(s_status_hide_timer);
        s_status_hide_timer = nullptr;
    }
    const bool to_album = to_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album);
    if (!Display::get_instance().send_camera_task([generation]() {
            if (generation == s_preview_generation.load(std::memory_order_relaxed)) camera_capture::stop();
        }, to_album ? 450 : 0)) {
        camera_capture::stop();
    }
    if (!to_album) {
        ai_agents_camera_resume_audio();
    }

    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }

    return true;
}

void ScreenCamera::dump_screenshot()
{
    dump_screen_jpeg("SHOTC");
}
