#include "modules/audio/media_focus.hpp"
/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <algorithm>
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
#include "modules/config/watch_config.hpp"
#include "modules/hardware/status_led.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/storage/storage_manager.hpp"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include <atomic>
#include <climits>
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
extern lv_font_t font_ui_28;
extern lv_font_t font_weather_56;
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
constexpr int kStatusMaxWidth = 210;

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
std::atomic<uint32_t> s_preview_started{0};
std::atomic<uint32_t> s_preview_failed{0};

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
        const uint64_t id = media_sort::parse_camera_sequence(ent->d_name, true);
        if (id > 0 && id <= static_cast<uint64_t>(INT_MAX) && static_cast<int>(id) > max_id) {
            max_id = static_cast<int>(id);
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

    /* Grab a native HD RGB565 frame (1280x720, stepping down gracefully if fragmented)
       from the capture loop; fall back to the centered active preview crop if unavailable. */
    uint16_t *hd_buf = nullptr;
    int enc_w = 0;
    int enc_h = 0;
    const uint16_t *src = nullptr;
    if (generation == s_preview_generation.load() &&
        camera_capture::capture_hd_snapshot(&hd_buf, &enc_w, &enc_h, 1200) &&
        hd_buf != nullptr && generation == s_preview_generation.load()) {
        src = hd_buf;
        if (fallback_preview != nullptr) {
            heap_caps_free(fallback_preview);
            fallback_preview = nullptr;
        }
    } else if (fallback_preview != nullptr) {
        src = fallback_preview;
        enc_w = fallback_w;
        enc_h = fallback_h;
    }

    bool saved = false;
    char status_msg[56] = "拍照失败";
    uint32_t status_ms = 1500;
    if (src != nullptr) {
        uint8_t *jpg = nullptr;
        size_t jpg_size = 0;
        // Preserve edges in still photos without changing the stream or recorder bitrate.
        if (hw_jpeg::encode_rgb565(src, enc_w, enc_h, 90, &jpg, &jpg_size) && jpg != nullptr && jpg_size > 0) {
            const auto res = storage::save_photo_ex(jpg, jpg_size);
            switch (res.status) {
            case storage::PhotoSaveStatus::SavedSd:
                snprintf(status_msg, sizeof(status_msg), "已保存 %dx%d", enc_w, enc_h);
                saved = true;
                Display::get_instance().refresh_storage_screens(true);
                break;
            case storage::PhotoSaveStatus::SavedFlash:
                snprintf(status_msg, sizeof(status_msg), "无SD卡 已存本机(%u/%u)",
                         static_cast<unsigned>(res.flash_count),
                         static_cast<unsigned>(storage::kMaxFlashPhotos));
                status_ms = 2000;
                saved = true;
                Display::get_instance().refresh_storage_screens(true);
                break;
            case storage::PhotoSaveStatus::FlashLimitReached:
                snprintf(status_msg, sizeof(status_msg), "%s",
                         storage::sd_unsupported_fs() ? "仅支持FAT32格式SD卡" : "无SD卡限存3张，请插FAT32卡");
                status_ms = 2400;
                break;
            case storage::PhotoSaveStatus::NoSpace:
                snprintf(status_msg, sizeof(status_msg), "%s",
                         storage::sd_ready() ? "SD卡空间不足" : "本机空间不足，请插FAT32卡");
                status_ms = 2200;
                break;
            default:
                snprintf(status_msg, sizeof(status_msg), "%s",
                         storage::sd_unsupported_fs() ? "仅支持FAT32格式SD卡" : "拍照失败");
                status_ms = 2000;
                break;
            }
            heap_caps_free(jpg);
        }
    }

    if (hd_buf != nullptr) {
        camera_capture::release_hd_snapshot(hd_buf);
    }
    if (fallback_preview != nullptr) {
        heap_caps_free(fallback_preview);
    }
    s_capture_busy.store(false);

    std::string msg(status_msg);
    (void)saved;
    Display::get_instance().send_display_task([self, generation, msg, status_ms]() {
        if (s_is_active && generation == s_preview_generation.load() && self != nullptr) {
            self->show_status(msg.c_str(), status_ms);
            self->on_capture_or_record_finished();
        }
    });
}

/* Trigger non-blocking HD hardware JPEG capture on Core 0 (PSRAM stack) so LVGL never freezes. */
void on_capture_clicked(lv_event_t *event)
{
    if (!s_is_active || !Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
    if (self != nullptr) {
        self->trigger_photo_capture();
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
    int idx = sd ? next_video_index() : 0;
    char path[96];
    snprintf(path, sizeof(path), "%s/rec_%04d.mp4", storage::record_dir().c_str(), idx);
    const std::string partial_path = std::string(path) + ".part";
    const bool square_fov = camera_capture::is_fullscreen_crop();
    // Tuned from live COM20 telemetry: 640x352 @ 20fps sustains ~18-20fps with low DVP drops & smooth SD writes
    // (800x448 saturated PSRAM/PPA bandwidth to 13.1fps & 269ms SD spikes).
    camera_capture::suspend_hd_snapshot_pool();
    int rec_w = square_fov ? 360 : 640;
    int rec_h = square_fov ? 360 : 352;
    int rec_fps = 20;
    size_t frame_bytes = ((static_cast<size_t>(rec_w) * rec_h * sizeof(uint16_t)) +
                          camera_capture::kFrameAlign - 1) & ~(camera_capture::kFrameAlign - 1);
    auto *frame_buf = sd ? static_cast<uint8_t *>(heap_caps_aligned_alloc(
                              camera_capture::kFrameAlign, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    auto *staging = frame_buf ? static_cast<uint8_t *>(heap_caps_aligned_alloc(
                                   camera_capture::kFrameAlign, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    if (sd && !square_fov && (!frame_buf || !staging)) {
        heap_caps_free(staging);
        heap_caps_free(frame_buf);
        rec_w = 512;
        rec_h = 288;
        rec_fps = 20;
        frame_bytes = ((static_cast<size_t>(rec_w) * rec_h * sizeof(uint16_t)) +
                       camera_capture::kFrameAlign - 1) & ~(camera_capture::kFrameAlign - 1);
        frame_buf = static_cast<uint8_t *>(heap_caps_aligned_alloc(
            camera_capture::kFrameAlign, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        staging = frame_buf ? static_cast<uint8_t *>(heap_caps_aligned_alloc(
            camera_capture::kFrameAlign, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    }
    if (frame_buf && staging) {
        esp_cache_msync(frame_buf, frame_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
        esp_cache_msync(staging, frame_bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    }
    const bool camera_owned = staging && s_recording.load(std::memory_order_acquire) &&
                              watch_audio::sync_focus() && !watch_audio::high_priority() &&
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
    bool write_ok = camera_owned && recorder.begin(partial_path, rec_w, rec_h, rec_fps, mic_opened,
                                                   media_decoder::Mp4Recorder::VideoCodec::Mjpeg);
    ESP_LOGI(TAG, "Recording setup: %dx%d @ %dfps camera=%d mic=%d aac=%d",
             rec_w, rec_h, rec_fps, camera_owned, mic_opened, recorder.audio_enabled());
    const int64_t t_start_us = esp_timer_get_time();
    const std::time_t recorded_at = std::time(nullptr);
    const bool subscribed = write_ok && camera_capture::start_record_frames(staging, rec_w, rec_h, square_fov);
    write_ok = subscribed;
    /* Keep physical green LED strictly OFF during video recording (avoid green tint on footage);
       visual REC feedback is shown via the blinking red dot beside the top recording timer. */
    status_led::clear_camera_lights();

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
            !watch_intercom::foreground_call() && !watch_audio::playback_focus.alert() && s_recording.load(std::memory_order_acquire)) {
        if (camera_capture::wait_record_frame(frame_buf, frame) && s_recording.load(std::memory_order_acquire)) {
            ++frames_received;
            const uint32_t pts_ms = static_cast<uint32_t>(std::max<int64_t>(0, frame.captured_us - t_start_us) / 1000);
            media_decoder::Mp4Recorder::FrameTimes times;
            write_ok = recorder.write_rgb565_frame(reinterpret_cast<const uint16_t *>(frame_buf),
                                                   frame_bytes, pts_ms, times, 65);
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
    camera_capture::resume_hd_snapshot_pool();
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
        storage::PublishResult pub = storage::PublishResult::Failed;
        for (int attempt = 0; attempt < 16; ++attempt) {
            pub = storage::publish_new_file(partial_path, path, 0);
            if (pub != storage::PublishResult::Exists || idx >= INT_MAX) break;
            ++idx;
            snprintf(path, sizeof(path), "%s/rec_%04d.mp4", storage::record_dir().c_str(), idx);
        }
        if (pub == storage::PublishResult::Saved) {
            saved = true;
            if (media_decoder::valid_media_time(capture_time)) {
                if (stat(path, &st) != 0 || !media_decoder::valid_media_time(st.st_mtime)) {
                    const struct utimbuf times{capture_time, capture_time};
                    (void)utime(path, &times);
                }
            } else {
                storage::note_unsynced_media(path, t_start_us, true);
                ESP_LOGI(TAG, "Recording %s saved with unsynced clock; queued for backfill", path);
            }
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
        // A muxer can successfully finalize the playable prefix even after
        // the following frame failed. Preserve it, but never report full success.
        if (!write_ok) {
            snprintf(done_msg, sizeof(done_msg), "录像中断，已保存部分");
            watch_alarm::AlarmManager::get_instance().push_notification(
                "录像中断", "已保存部分，请检查 SD 卡", "相机");
        } else {
            snprintf(done_msg, sizeof(done_msg), "已存 rec_%04d.mp4 (%.1fMB)", idx, mb);
        }
        const double real_fps = static_cast<double>(frames_written) * 1000.0 / static_cast<double>(capture_ms);
        ESP_LOGI(TAG, "Saved %s: %u/%u/%u video frames (%.1f fps), %u AAC packets, %u bytes, %lld ms, max us PPA=%lld JPEG=%lld MP4=%lld",
                 path, (unsigned)frames_written, (unsigned)frames_received, (unsigned)frame.sequence, real_fps,
                 (unsigned)audio_pkts, (unsigned)final_bytes, (long long)capture_ms,
                 (long long)convert_max_us, (long long)encode_max_us, (long long)mux_max_us);
        if (write_ok && audio_pkts == 0) {
            watch_alarm::AlarmManager::get_instance().push_notification("录像已保存", "这段录像没有录到声音", "相机");
        }
    } else {
        ESP_LOGW(TAG, "Recording not saved: video=%u AAC=%u ready=%d", (unsigned)frames_written,
                 (unsigned)audio_pkts, storage::sd_ready());
        const char *sd_error = storage::sd_ready() ? nullptr : storage::sd_unavailable_message();
        if (sd_error) snprintf(done_msg, sizeof(done_msg), "%s", sd_error);
        watch_alarm::AlarmManager::get_instance().push_notification(
            "录像保存失败", sd_error ? sd_error : "请检查麦克风与 SD 卡后重试", "相机");
    }

    status_led::set(status_led::Source::CameraRecording, false);
    s_recording.store(false, std::memory_order_release);
    watch_audio::set_owner(watch_audio::AudioOwner::Recording, false);
    s_record_worker_active.store(false, std::memory_order_release);
    Display::get_instance().send_display_task([self, generation, msg = std::string(done_msg)]() {
        if (!s_record_worker_active.load()) {
            update_video_btn_ui(false);
            if (self) self->set_rec_dot_active(false);
            if (s_is_active && generation == s_preview_generation.load() && self) {
                self->show_status(msg.c_str(), 1800);
                self->on_capture_or_record_finished(500);
            }
        }
    });
}

void stop_recording_if_active()
{
    if (s_recording.exchange(false, std::memory_order_acq_rel)) {
        status_led::set(status_led::Source::CameraRecording, false);
        update_video_btn_ui(false);
    }
}

void on_video_clicked(lv_event_t *event)
{
    if (!s_is_active || !Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
    if (self != nullptr) {
        self->trigger_video_toggle();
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

void ScreenCamera::set_rec_dot_active(bool active)
{
    if (!active) {
        if (rec_dot_timer_) {
            lv_timer_delete(rec_dot_timer_);
            rec_dot_timer_ = nullptr;
        }
        rec_dot_lit_ = true;
        if (rec_dot_) lv_obj_add_flag(rec_dot_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (rec_dot_) {
        rec_dot_lit_ = true;
        lv_obj_set_style_bg_opa(rec_dot_, LV_OPA_COVER, 0);
        lv_obj_remove_flag(rec_dot_, LV_OBJ_FLAG_HIDDEN);
    }
    if (!rec_dot_timer_) {
        rec_dot_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenCamera *>(lv_timer_get_user_data(t));
            if (!self || !self->rec_dot_) return;
            if (!s_recording.load(std::memory_order_acquire)) {
                self->set_rec_dot_active(false);
                return;
            }
            self->rec_dot_lit_ = !self->rec_dot_lit_;
            lv_obj_set_style_bg_opa(self->rec_dot_, self->rec_dot_lit_ ? LV_OPA_COVER : 55, 0);
        }, 520, this);
    }
}

void ScreenCamera::show_status(const char *text, uint32_t auto_hide_ms)
{
    if (status_ == nullptr || status_pill_ == nullptr) {
        return;
    }
    if (s_status_hide_timer != nullptr) {
        lv_timer_delete(s_status_hide_timer);
        s_status_hide_timer = nullptr;
    }
    if (text == nullptr || text[0] == '\0') {
        lv_obj_add_flag(status_pill_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_label_set_text(status_, text);
    const bool rec_active = s_recording.load(std::memory_order_acquire);
    set_rec_dot_active(rec_active);
    const bool voice_btn_visible = voice_btn_ && !lv_obj_has_flag(voice_btn_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(status_pill_, LV_ALIGN_TOP_MID, 0, voice_btn_visible ? 52 : kStatusOffsetY);
    lv_obj_remove_flag(status_pill_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(status_pill_);
    if (auto_hide_ms > 0) {
        s_status_hide_timer = lv_timer_create([](lv_timer_t *timer) {
            s_status_hide_timer = nullptr;
            auto *self = static_cast<ScreenCamera *>(lv_timer_get_user_data(timer));
            if (self != nullptr && self->status_pill_ != nullptr) {
                lv_obj_add_flag(self->status_pill_, LV_OBJ_FLAG_HIDDEN);
            }
        }, auto_hide_ms, this);
        if (s_status_hide_timer) lv_timer_set_repeat_count(s_status_hide_timer, 1);
    }
}

void ScreenCamera::hide_zoom_pill()
{
    if (zoom_hide_timer_ != nullptr) {
        lv_timer_delete(zoom_hide_timer_);
        zoom_hide_timer_ = nullptr;
    }
    if (zoom_pill_ != nullptr) {
        lv_obj_add_flag(zoom_pill_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenCamera::show_zoom_pill(float z, uint32_t auto_hide_ms)
{
    if (zoom_pill_ == nullptr) return;
    if (zoom_hide_timer_ != nullptr) {
        lv_timer_delete(zoom_hide_timer_);
        zoom_hide_timer_ = nullptr;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%.1fx", static_cast<double>(z));
    if (strcmp(lv_label_get_text(zoom_pill_), buf) != 0) {
        lv_label_set_text(zoom_pill_, buf);
    }
    lv_obj_align(zoom_pill_, LV_ALIGN_TOP_MID, 0, 240);
    lv_obj_remove_flag(zoom_pill_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(zoom_pill_);
    if (auto_hide_ms > 0) {
        zoom_hide_timer_ = lv_timer_create([](lv_timer_t *timer) {
            auto *self = static_cast<ScreenCamera *>(lv_timer_get_user_data(timer));
            if (self != nullptr) {
                self->zoom_hide_timer_ = nullptr;
                if (self->zoom_pill_ != nullptr) {
                    lv_obj_add_flag(self->zoom_pill_, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }, auto_hide_ms, this);
        if (zoom_hide_timer_) lv_timer_set_repeat_count(zoom_hide_timer_, 1);
    }
}

void ScreenCamera::reset_zoom_state()
{
    drag_axis_ = DragAxis::None;
    zoom_dragging_ = false;
    zoom_gesture_guard_until_us_ = 0;
    zoom_ = camera_capture::set_zoom(1.0f);
    hide_zoom_pill();
}

bool ScreenCamera::owns_zoom_gesture() const
{
    return zoom_dragging_ ||
           esp_timer_get_time() < zoom_gesture_guard_until_us_;
}

void ScreenCamera::stop_voice_wave_anim()
{
    if (voice_anim_timer_) {
        lv_timer_delete(voice_anim_timer_);
        voice_anim_timer_ = nullptr;
    }
    voice_anim_phase_ = 0;
}

void ScreenCamera::update_voice_btn_ui()
{
    if (!voice_btn_ || !voice_mic_wrap_) return;
    const bool feature_on = watch_config::get().camera_voice_shutter;
    const bool rec_active = s_recording.load(std::memory_order_acquire) || s_record_worker_active.load(std::memory_order_acquire);
    const bool show = feature_on && !rec_active && !s_photo_review;
    if (!show) {
        stop_voice_wave_anim();
        lv_obj_add_flag(voice_btn_, LV_OBJ_FLAG_HIDDEN);
        if (status_pill_ && !lv_obj_has_flag(status_pill_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_align(status_pill_, LV_ALIGN_TOP_MID, 0, kStatusOffsetY);
        }
        return;
    }
    const bool was_hidden = lv_obj_has_flag(voice_btn_, LV_OBJ_FLAG_HIDDEN);
    if (was_hidden) {
        lv_obj_remove_flag(voice_btn_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(voice_btn_);
    }

    auto set_mic_color = [this](uint32_t hex) {
        const lv_color_t c = lv_color_hex(hex);
        if (voice_mic_head_) lv_obj_set_style_bg_color(voice_mic_head_, c, 0);
        if (voice_mic_arc_) lv_obj_set_style_arc_color(voice_mic_arc_, c, LV_PART_MAIN);
        if (voice_mic_stem_) lv_obj_set_style_bg_color(voice_mic_stem_, c, 0);
        if (voice_mic_base_) lv_obj_set_style_bg_color(voice_mic_base_, c, 0);
    };

    if (voice_listening_) {
        /* Luminous emerald capsule with crisp white vector mic + 3 animated acoustic bars.
           Width 70, height 34, radius 17 at y=10 -> corner radius distance 171.2 <= R_safe(172). */
        lv_obj_set_size(voice_btn_, 70, 34);
        lv_obj_align(voice_btn_, LV_ALIGN_TOP_MID, 0, 10);
        lv_obj_set_style_bg_color(voice_btn_, lv_color_hex(0x16A34A), 0);
        lv_obj_set_style_bg_opa(voice_btn_, 242, 0);
        lv_obj_set_style_border_width(voice_btn_, 1, 0);
        lv_obj_set_style_border_color(voice_btn_, lv_color_hex(0x6EE7B7), 0);
        lv_obj_set_style_border_opa(voice_btn_, 210, 0);
        lv_obj_align(voice_mic_wrap_, LV_ALIGN_CENTER, -13, 0);
        set_mic_color(0xFFFFFF);
        for (int i = 0; i < 3; ++i) {
            if (voice_bars_[i]) lv_obj_remove_flag(voice_bars_[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (!voice_anim_timer_) {
            voice_anim_phase_ = 0;
            voice_anim_timer_ = lv_timer_create([](lv_timer_t *t) {
                auto *self = static_cast<ScreenCamera *>(lv_timer_get_user_data(t));
                if (!self || !self->voice_listening_ || !s_is_active) return;
                static constexpr int kWaveH[6][3] = {
                    {6, 14, 8}, {10, 8, 14}, {14, 12, 6},
                    {8, 16, 10}, {6, 10, 14}, {12, 6, 8},
                };
                const uint8_t p = self->voice_anim_phase_ % 6;
                self->voice_anim_phase_ = (p + 1) % 6;
                for (int i = 0; i < 3; ++i) {
                    if (self->voice_bars_[i]) {
                        lv_obj_set_height(self->voice_bars_[i], kWaveH[p][i]);
                    }
                }
            }, 170, this);
        }
    } else {
        stop_voice_wave_anim();
        /* Smoked obsidian pill with muted cool-silver vector mic (unmistakably OFF). */
        lv_obj_set_size(voice_btn_, 46, 34);
        lv_obj_align(voice_btn_, LV_ALIGN_TOP_MID, 0, 10);
        lv_obj_set_style_bg_color(voice_btn_, lv_color_hex(0x1A202C), 0);
        lv_obj_set_style_bg_opa(voice_btn_, 225, 0);
        lv_obj_set_style_border_width(voice_btn_, 1, 0);
        lv_obj_set_style_border_color(voice_btn_, lv_color_hex(0x475569), 0);
        lv_obj_set_style_border_opa(voice_btn_, 170, 0);
        lv_obj_align(voice_mic_wrap_, LV_ALIGN_CENTER, 0, 0);
        set_mic_color(0x94A3B8);
        for (int i = 0; i < 3; ++i) {
            if (voice_bars_[i]) lv_obj_add_flag(voice_bars_[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (status_pill_ && !lv_obj_has_flag(status_pill_, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_align(status_pill_, LV_ALIGN_TOP_MID, 0, 52);
    }
}

void ScreenCamera::set_voice_shutter_enabled(bool enable, bool user_initiated)
{
    if (voice_rearm_timer_) {
        lv_timer_delete(voice_rearm_timer_);
        voice_rearm_timer_ = nullptr;
    }
    if (!enable) {
        voice_listening_ = false;
        ai_agents_stop_camera_voice_shutter();
        update_voice_btn_ui();
        if (user_initiated) {
            voice_restore_after_action_ = false;
            show_status("语音快门已关闭", 1200);
        }
        return;
    }
    if (!watch_config::get().camera_voice_shutter || !s_is_active ||
        s_recording.load(std::memory_order_acquire) || s_record_worker_active.load(std::memory_order_acquire)) {
        voice_listening_ = false;
        update_voice_btn_ui();
        return;
    }
    voice_restore_after_action_ = true;
    const uint32_t gen = s_preview_generation.load(std::memory_order_relaxed);
    const bool ok = ai_agents_start_camera_voice_shutter(
        [this, gen](bool is_video) {
            Display::get_instance().send_display_task([this, gen, is_video]() {
                if (!s_is_active || gen != s_preview_generation.load(std::memory_order_relaxed)) return;
                voice_listening_ = false;
                update_voice_btn_ui();
                trigger_voice_countdown(is_video);
            });
        },
        [this, gen](const std::string &err) {
            Display::get_instance().send_display_task([this, gen, err]() {
                if (!s_is_active || gen != s_preview_generation.load(std::memory_order_relaxed)) return;
                voice_listening_ = false;
                voice_restore_after_action_ = false;
                update_voice_btn_ui();
                if (!err.empty()) show_status(err.c_str(), 1800);
            });
        });
    voice_listening_ = ok;
    update_voice_btn_ui();
    if (ok && user_initiated) {
        show_status("说\"拍照\"或\"录像\"", 1800);
    }
}

void ScreenCamera::cancel_voice_countdown(bool restore_voice)
{
    if (countdown_timer_) {
        lv_timer_delete(countdown_timer_);
        countdown_timer_ = nullptr;
    }
    if (led_settle_timer_) {
        lv_timer_delete(led_settle_timer_);
        led_settle_timer_ = nullptr;
    }
    countdown_active_ = false;
    countdown_remaining_ = 0;
    if (countdown_shadow_) {
        lv_obj_add_flag(countdown_shadow_, LV_OBJ_FLAG_HIDDEN);
    }
    if (countdown_lbl_) {
        lv_anim_delete(countdown_lbl_, nullptr);
        lv_obj_add_flag(countdown_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
    if (restore_voice && voice_restore_after_action_ && s_is_active &&
        watch_config::get().camera_voice_shutter && !s_recording.load(std::memory_order_acquire)) {
        set_voice_shutter_enabled(true, false);
    }
}

void ScreenCamera::trigger_voice_countdown(bool is_video)
{
    if (!s_is_active || s_photo_review || s_recording.load(std::memory_order_acquire) ||
        s_record_worker_active.load(std::memory_order_acquire)) {
        return;
    }
    if (is_video) {
        if (!storage::sd_ready()) {
            show_status(storage::sd_unsupported_fs() ? "录像需FAT32格式SD卡" : storage::sd_unavailable_message(), 2200);
            if (voice_restore_after_action_) set_voice_shutter_enabled(true, false);
            return;
        }
        if (storage::check_sd_space(8ULL * 1024ULL * 1024ULL, 2ULL * 1024ULL * 1024ULL) == storage::SdSpace::Insufficient) {
            show_status("SD卡空间不足，无法录像", 2200);
            if (voice_restore_after_action_) set_voice_shutter_enabled(true, false);
            return;
        }
    } else if (!storage::sd_ready() && storage::count_flash_photos() >= storage::kMaxFlashPhotos) {
        show_status(storage::sd_unsupported_fs() ? "仅支持FAT32格式SD卡" : "无SD卡限存3张，请插FAT32卡", 2400);
        if (voice_restore_after_action_) set_voice_shutter_enabled(true, false);
        return;
    }
    if (countdown_timer_) {
        lv_timer_delete(countdown_timer_);
        countdown_timer_ = nullptr;
    }
    if (led_settle_timer_) {
        lv_timer_delete(led_settle_timer_);
        led_settle_timer_ = nullptr;
    }
    /* Ensure mic/voice session is already stopped right at countdown start (3 s runway before MP4 mic open). */
    ai_agents_stop_camera_voice_shutter();
    voice_listening_ = false;
    update_voice_btn_ui();
    show_status(nullptr, 0);

    countdown_active_ = true;
    countdown_is_video_ = is_video;
    countdown_remaining_ = 3;

    if (countdown_shadow_ && countdown_lbl_) {
        lv_label_set_text(countdown_shadow_, "3");
        lv_label_set_text(countdown_lbl_, "3");
        lv_obj_set_style_text_color(countdown_lbl_, lv_color_hex(is_video ? 0xFF5252 : 0xFFFFFF), 0);
        lv_obj_remove_flag(countdown_shadow_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(countdown_lbl_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(countdown_shadow_);
        lv_obj_move_foreground(countdown_lbl_);
    }
    status_led::pulse(180);

    countdown_timer_ = lv_timer_create([](lv_timer_t *timer) {
        auto *self = static_cast<ScreenCamera *>(lv_timer_get_user_data(timer));
        if (!self || !s_is_active || !self->countdown_active_) {
            if (self) self->cancel_voice_countdown(false);
            return;
        }
        --self->countdown_remaining_;
        if (self->countdown_remaining_ > 0) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", self->countdown_remaining_);
            if (self->countdown_shadow_) lv_label_set_text(self->countdown_shadow_, buf);
            if (self->countdown_lbl_) lv_label_set_text(self->countdown_lbl_, buf);
            status_led::pulse(180);
            return;
        }
        const bool is_vid = self->countdown_is_video_;
        self->cancel_voice_countdown(false);
        /* Extinguish green LED BEFORE capturing/recording (~70 ms dark frame settle) to prevent green tint. */
        status_led::clear_camera_lights();
        self->countdown_is_video_ = is_vid;
        self->led_settle_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *s = static_cast<ScreenCamera *>(lv_timer_get_user_data(t));
            if (!s) return;
            s->led_settle_timer_ = nullptr;
            if (!s_is_active) return;
            if (s->countdown_is_video_) {
                s->trigger_video_toggle();
            } else {
                s->trigger_photo_capture();
            }
        }, 70, self);
        if (self->led_settle_timer_) lv_timer_set_repeat_count(self->led_settle_timer_, 1);
    }, 1000, this);
}

void ScreenCamera::on_capture_or_record_finished(uint32_t voice_rearm_delay_ms)
{
    update_voice_btn_ui();
    if (voice_rearm_timer_) {
        lv_timer_delete(voice_rearm_timer_);
        voice_rearm_timer_ = nullptr;
    }
    if (voice_restore_after_action_ && watch_config::get().camera_voice_shutter &&
        s_is_active && !s_recording.load(std::memory_order_acquire) &&
        !s_record_worker_active.load(std::memory_order_acquire) && !countdown_active_) {
        if (voice_rearm_delay_ms == 0) {
            set_voice_shutter_enabled(true, false);
        } else {
            voice_rearm_timer_ = lv_timer_create([](lv_timer_t *t) {
                auto *self = static_cast<ScreenCamera *>(lv_timer_get_user_data(t));
                if (!self) return;
                self->voice_rearm_timer_ = nullptr;
                if (self->voice_restore_after_action_ && watch_config::get().camera_voice_shutter &&
                    s_is_active && !s_recording.load(std::memory_order_acquire) &&
                    !s_record_worker_active.load(std::memory_order_acquire) && !self->countdown_active_) {
                    self->set_voice_shutter_enabled(true, false);
                }
            }, voice_rearm_delay_ms, this);
            if (voice_rearm_timer_) lv_timer_set_repeat_count(voice_rearm_timer_, 1);
        }
    }
}

void ScreenCamera::trigger_photo_capture()
{
    if (!s_is_active || s_view_buffer == nullptr) return;
    if (countdown_active_) cancel_voice_countdown(false);
    if (s_frames_shown == 0 || s_no_signal_ticks >= kNoSignalTicks || s_photo_review) {
        show_status("画面未就绪", 1500);
        return;
    }
    if (!storage::sd_ready() && storage::count_flash_photos() >= storage::kMaxFlashPhotos) {
        show_status(storage::sd_unsupported_fs() ? "仅支持FAT32格式SD卡" : "无SD卡限存3张，请插FAT32卡", 2400);
        on_capture_or_record_finished();
        return;
    }
    if (s_capture_busy.exchange(true)) return;
    voice_restore_after_action_ = voice_listening_ || voice_restore_after_action_;
    if (voice_listening_) {
        set_voice_shutter_enabled(false, false);
    }
    status_led::clear_camera_lights();
    show_status("正在保存...", 0);
    /* Drop transient LVGL decoded image cache if contiguous PSRAM is tight so native 1280x720 HD capture succeeds. */
    if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < 2500u * 1024u) {
        lv_image_cache_drop(nullptr);
    }

    int y0 = (s_last_y_begin >= 0 && s_last_y_end > s_last_y_begin && s_last_y_end <= kPhotoH) ? s_last_y_begin : 48;
    int y1 = (s_last_y_begin >= 0 && s_last_y_end > s_last_y_begin && s_last_y_end <= kPhotoH) ? s_last_y_end : 268;
    const int fb_w = kPhotoW;
    const int fb_h = std::max(16, y1 - y0);
    const size_t fb_bytes = ((static_cast<size_t>(fb_w) * fb_h * sizeof(uint16_t)) +
                             camera_capture::kFrameAlign - 1) & ~(camera_capture::kFrameAlign - 1);
    uint16_t *fb_copy = static_cast<uint16_t *>(heap_caps_aligned_alloc(
                            camera_capture::kFrameAlign, fb_bytes, MALLOC_CAP_SPIRAM));
    if (fb_copy != nullptr) {
        std::lock_guard lock(s_view_buffer_mutex);
        if (s_view_buffer != nullptr) {
            memcpy(fb_copy, s_view_buffer + static_cast<size_t>(y0) * kPhotoW,
                   static_cast<size_t>(fb_w) * fb_h * sizeof(uint16_t));
        }
    }

    auto *args = new (std::nothrow) AsyncCaptureArgs{this, fb_copy, fb_w, fb_h, s_preview_generation.load()};
    if (!args || watch_tasks::start_detached(async_capture_task, "cam_save", 8192, args, 5, 0) != pdPASS) {
        delete args;
        if (fb_copy != nullptr) heap_caps_free(fb_copy);
        s_capture_busy.store(false);
        show_status("保存任务启动失败", 1500);
        on_capture_or_record_finished();
    }
}

void ScreenCamera::trigger_video_toggle()
{
    if (!s_is_active) return;
    if (countdown_active_) cancel_voice_countdown(false);
    if (s_recording.load(std::memory_order_acquire)) {
        stop_recording_if_active();
        show_status("正在保存录像...", 0);
        return;
    }
    if (s_record_worker_active.load(std::memory_order_acquire)) return;
    if (watch_audio::high_priority()) {
        show_status("音频暂不可用", 1500);
        on_capture_or_record_finished();
        return;
    }
    if (!storage::sd_ready()) {
        show_status(storage::sd_unsupported_fs() ? "录像需FAT32格式SD卡" : storage::sd_unavailable_message(), 2200);
        on_capture_or_record_finished();
        return;
    }
    if (storage::check_sd_space(8ULL * 1024ULL * 1024ULL, 2ULL * 1024ULL * 1024ULL) == storage::SdSpace::Insufficient) {
        show_status("SD卡空间不足，无法录像", 2200);
        on_capture_or_record_finished();
        return;
    }
    if (s_frames_shown == 0 || s_no_signal_ticks >= kNoSignalTicks || s_photo_review) {
        show_status("画面未就绪", 1200);
        on_capture_or_record_finished();
        return;
    }
    voice_restore_after_action_ = voice_listening_ || voice_restore_after_action_;
    if (voice_listening_) {
        set_voice_shutter_enabled(false, false);
    }
    status_led::clear_camera_lights();
    watch_audio::set_owner(watch_audio::AudioOwner::Recording, true);
    s_record_worker_active.store(true, std::memory_order_release);
    s_recording.store(true, std::memory_order_release);
    update_video_btn_ui(true);
    update_voice_btn_ui(); // Replaces top voice icon with recording text!
    show_status("录像 00:00", 0);
    if (watch_tasks::start_detached(async_record_task, "cam_rec", 48 * 1024, this, 9, 1) != pdPASS) {
        s_recording.store(false, std::memory_order_release);
        watch_audio::set_owner(watch_audio::AudioOwner::Recording, false);
        s_record_worker_active.store(false, std::memory_order_release);
        update_video_btn_ui(false);
        show_status("录像启动失败", 1500);
        on_capture_or_record_finished();
    }
}

void ScreenCamera::release_preview_lease(uint32_t generation, int delay_ms)
{
    if (!Display::get_instance().send_camera_task([generation] {
            if (generation == s_preview_generation.load(std::memory_order_relaxed)) camera_capture::stop();
        }, delay_ms)) {
        camera_capture::stop();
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
    reset_zoom_state();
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
    /* Single-finger vertical slide digital zoom (up = zoom in, down = zoom out).
       Direction-locked so horizontal right-swipe exits Camera cleanly without conflict. */
    lv_obj_add_event_cb(image_, [](lv_event_t *event) {
        if (!s_is_active || s_photo_review) return;
        auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
        if (self == nullptr) return;
        const lv_event_code_t code = lv_event_get_code(event);
        if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
            code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) {
            return;
        }
        lv_indev_t *indev = lv_event_get_indev(event);
        lv_point_t pt = self->press_pt_;
        if (indev != nullptr) {
            lv_indev_get_point(indev, &pt);
        }
        const int64_t now_us = esp_timer_get_time();

        if (code == LV_EVENT_PRESSED) {
            self->press_pt_ = pt;
            self->press_us_ = now_us;
            self->drag_start_zoom_ = self->zoom_;
            self->drag_axis_ = DragAxis::None;
            self->zoom_dragging_ = false;
        } else if (code == LV_EVENT_PRESSING) {
            if (self->countdown_active_) return;
            const int dx = pt.x - self->press_pt_.x;
            const int dy = self->press_pt_.y - pt.y; // drag UP = positive = zoom IN
            if (self->drag_axis_ == DragAxis::None && (std::abs(dx) >= 8 || std::abs(dy) >= 8)) {
                if (std::abs(dy) * 10 > std::abs(dx) * 12) {
                    self->drag_axis_ = DragAxis::Vertical;
                    self->zoom_dragging_ = true;
                    self->show_zoom_pill(self->zoom_, 0);
                } else {
                    self->drag_axis_ = DragAxis::Horizontal;
                }
            }
            if (self->zoom_dragging_) {
                const float req = self->drag_start_zoom_ + static_cast<float>(dy) * (2.2f / 150.0f);
                const float applied = camera_capture::set_zoom(req);
                self->zoom_ = applied;
                self->show_zoom_pill(applied, 0);
            }
        } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            if (self->zoom_dragging_) {
                self->zoom_dragging_ = false;
                self->zoom_gesture_guard_until_us_ = now_us + 260000LL;
                self->show_zoom_pill(self->zoom_, 1500);
            } else if (self->countdown_active_ && code == LV_EVENT_RELEASED) {
                const int dx = std::abs(pt.x - self->press_pt_.x);
                const int dy = std::abs(pt.y - self->press_pt_.y);
                if (dx <= 20 && dy <= 20) {
                    self->show_status("已取消倒计时", 1200);
                    self->cancel_voice_countdown(true);
                }
            }
            self->drag_axis_ = DragAxis::None;
        }
    }, LV_EVENT_ALL, this);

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

    status_pill_ = lv_obj_create(root_);
    lv_obj_remove_style_all(status_pill_);
    lv_obj_set_size(status_pill_, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(status_pill_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(status_pill_, 175, 0);
    lv_obj_set_style_radius(status_pill_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(status_pill_, 12, 0);
    lv_obj_set_style_pad_ver(status_pill_, 4, 0);
    lv_obj_set_style_pad_column(status_pill_, 6, 0);
    lv_obj_set_flex_flow(status_pill_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(status_pill_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(status_pill_, LV_ALIGN_TOP_MID, 0, kStatusOffsetY);
    lv_obj_add_flag(status_pill_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(status_pill_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(status_pill_, LV_OBJ_FLAG_SCROLLABLE);

    rec_dot_ = lv_obj_create(status_pill_);
    lv_obj_remove_style_all(rec_dot_);
    lv_obj_set_size(rec_dot_, 9, 9);
    lv_obj_set_style_radius(rec_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(rec_dot_, lv_color_hex(0xFF3B30), 0);
    lv_obj_set_style_bg_opa(rec_dot_, LV_OPA_COVER, 0);
    lv_obj_add_flag(rec_dot_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(rec_dot_, LV_OBJ_FLAG_CLICKABLE);

    status_ = lv_label_create(status_pill_);
    lv_label_set_text(status_, "");
    lv_label_set_long_mode(status_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_max_width(status_, kStatusMaxWidth, 0);
    lv_obj_set_style_text_align(status_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_font(status_, &font_ui_14, 0);
    lv_obj_remove_flag(status_, LV_OBJ_FLAG_CLICKABLE);

    /* Top Voice Shutter toggle pill (shown only when enabled in Settings & not recording).
       Hand-crafted crisp vector microphone + 3 animated live acoustic bars when listening. */
    voice_btn_ = lv_obj_create(root_);
    lv_obj_remove_style_all(voice_btn_);
    lv_obj_set_size(voice_btn_, 46, 34);
    lv_obj_align(voice_btn_, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_set_style_radius(voice_btn_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(voice_btn_, lv_color_hex(0x1A202C), 0);
    lv_obj_set_style_bg_opa(voice_btn_, 225, 0);
    lv_obj_set_style_bg_color(voice_btn_, lv_color_hex(0x2D3748), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(voice_btn_, 1, 0);
    lv_obj_set_style_border_color(voice_btn_, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_opa(voice_btn_, 170, 0);
    lv_obj_set_ext_click_area(voice_btn_, 12);
    lv_obj_add_flag(voice_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(voice_btn_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(voice_btn_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(voice_btn_, [](lv_event_t *event) {
        if (!s_is_active || !Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
        if (!self) return;
        if (self->countdown_active_) {
            self->show_status("已取消倒计时", 1200);
            self->cancel_voice_countdown(false);
            return;
        }
        self->set_voice_shutter_enabled(!self->voice_listening_, true);
    }, LV_EVENT_SHORT_CLICKED, this);

    voice_mic_wrap_ = lv_obj_create(voice_btn_);
    lv_obj_remove_style_all(voice_mic_wrap_);
    lv_obj_set_size(voice_mic_wrap_, 18, 22);
    lv_obj_center(voice_mic_wrap_);
    lv_obj_remove_flag(voice_mic_wrap_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(voice_mic_wrap_, LV_OBJ_FLAG_SCROLLABLE);

    voice_mic_head_ = lv_obj_create(voice_mic_wrap_);
    lv_obj_remove_style_all(voice_mic_head_);
    lv_obj_set_size(voice_mic_head_, 6, 11);
    lv_obj_set_style_radius(voice_mic_head_, 3, 0);
    lv_obj_set_style_bg_color(voice_mic_head_, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_style_bg_opa(voice_mic_head_, LV_OPA_COVER, 0);
    lv_obj_align(voice_mic_head_, LV_ALIGN_TOP_MID, 0, 1);
    lv_obj_remove_flag(voice_mic_head_, LV_OBJ_FLAG_CLICKABLE);

    voice_mic_arc_ = lv_arc_create(voice_mic_wrap_);
    lv_obj_remove_style_all(voice_mic_arc_);
    lv_obj_set_size(voice_mic_arc_, 14, 14);
    lv_arc_set_bg_angles(voice_mic_arc_, 0, 180);
    lv_arc_set_angles(voice_mic_arc_, 0, 0);
    lv_obj_set_style_arc_width(voice_mic_arc_, 2, LV_PART_MAIN);
    lv_obj_set_style_arc_color(voice_mic_arc_, lv_color_hex(0x94A3B8), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(voice_mic_arc_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(voice_mic_arc_, true, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(voice_mic_arc_, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(voice_mic_arc_, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_align(voice_mic_arc_, LV_ALIGN_TOP_MID, 0, 2);
    lv_obj_remove_flag(voice_mic_arc_, LV_OBJ_FLAG_CLICKABLE);

    voice_mic_stem_ = lv_obj_create(voice_mic_wrap_);
    lv_obj_remove_style_all(voice_mic_stem_);
    lv_obj_set_size(voice_mic_stem_, 2, 4);
    lv_obj_set_style_bg_color(voice_mic_stem_, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_style_bg_opa(voice_mic_stem_, LV_OPA_COVER, 0);
    lv_obj_align(voice_mic_stem_, LV_ALIGN_TOP_MID, 0, 16);
    lv_obj_remove_flag(voice_mic_stem_, LV_OBJ_FLAG_CLICKABLE);

    voice_mic_base_ = lv_obj_create(voice_mic_wrap_);
    lv_obj_remove_style_all(voice_mic_base_);
    lv_obj_set_size(voice_mic_base_, 8, 2);
    lv_obj_set_style_radius(voice_mic_base_, 1, 0);
    lv_obj_set_style_bg_color(voice_mic_base_, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_style_bg_opa(voice_mic_base_, LV_OPA_COVER, 0);
    lv_obj_align(voice_mic_base_, LV_ALIGN_TOP_MID, 0, 19);
    lv_obj_remove_flag(voice_mic_base_, LV_OBJ_FLAG_CLICKABLE);

    static constexpr int kMiniWaveH[3] = {6, 14, 8};
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *bar = lv_obj_create(voice_btn_);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 3, kMiniWaveH[i]);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_bg_color(bar, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_align(bar, LV_ALIGN_CENTER, 7 + i * 6, 0);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
        voice_bars_[i] = bar;
    }

    /* Minimalist floating countdown digit (crisp 56px numeral + soft drop shadow, zero visual clutter) */
    countdown_shadow_ = lv_label_create(root_);
    lv_label_set_text(countdown_shadow_, "3");
    lv_obj_set_style_text_font(countdown_shadow_, &font_weather_56, 0);
    lv_obj_set_style_text_color(countdown_shadow_, lv_color_black(), 0);
    lv_obj_set_style_text_opa(countdown_shadow_, 155, 0);
    lv_obj_align(countdown_shadow_, LV_ALIGN_CENTER, 2, -20);
    lv_obj_remove_flag(countdown_shadow_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(countdown_shadow_, LV_OBJ_FLAG_HIDDEN);

    countdown_lbl_ = lv_label_create(root_);
    lv_label_set_text(countdown_lbl_, "3");
    lv_obj_set_style_text_font(countdown_lbl_, &font_weather_56, 0);
    lv_obj_set_style_text_color(countdown_lbl_, lv_color_white(), 0);
    lv_obj_align(countdown_lbl_, LV_ALIGN_CENTER, 0, -22);
    lv_obj_remove_flag(countdown_lbl_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(countdown_lbl_, LV_OBJ_FLAG_HIDDEN);

    /* Transient phone-style digital zoom indicator above the shutter (tap to reset 1.0x). */
    zoom_pill_ = lv_label_create(root_);
    lv_label_set_text(zoom_pill_, "1.0x");
    lv_obj_set_style_text_align(zoom_pill_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(zoom_pill_, lv_color_hex(watch_ui::C_AMBER), 0);
    lv_obj_set_style_text_font(zoom_pill_, &font_ui_14, 0);
    lv_obj_set_style_bg_color(zoom_pill_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(zoom_pill_, 190, 0);
    lv_obj_set_style_border_width(zoom_pill_, 1, 0);
    lv_obj_set_style_border_color(zoom_pill_, lv_color_hex(watch_ui::C_AMBER), 0);
    lv_obj_set_style_border_opa(zoom_pill_, 120, 0);
    lv_obj_set_style_radius(zoom_pill_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(zoom_pill_, 10, 0);
    lv_obj_set_style_pad_ver(zoom_pill_, 3, 0);
    lv_obj_align(zoom_pill_, LV_ALIGN_TOP_MID, 0, 240);
    lv_obj_add_flag(zoom_pill_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(zoom_pill_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(zoom_pill_, 8);
    lv_obj_add_event_cb(zoom_pill_, [](lv_event_t *event) {
        if (!s_is_active || !Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
        if (!self) return;
        self->zoom_ = camera_capture::set_zoom(1.0f);
        self->show_zoom_pill(self->zoom_, 1000);
    }, LV_EVENT_SHORT_CLICKED, this);
}

void ScreenCamera::destroy_ui()
{
    set_rec_dot_active(false);
    set_rec_dot_active(false);
    stop_voice_wave_anim();
    cancel_voice_countdown(false);
    if (voice_rearm_timer_) {
        lv_timer_delete(voice_rearm_timer_);
        voice_rearm_timer_ = nullptr;
    }
    hide_zoom_pill();
    if (root_ != nullptr) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    image_ = nullptr;
    status_pill_ = nullptr;
    rec_dot_ = nullptr;
    status_ = nullptr;
    voice_btn_ = nullptr;
    voice_mic_wrap_ = nullptr;
    voice_mic_head_ = nullptr;
    voice_mic_arc_ = nullptr;
    voice_mic_stem_ = nullptr;
    voice_mic_base_ = nullptr;
    for (int i = 0; i < 3; ++i) voice_bars_[i] = nullptr;
    countdown_shadow_ = nullptr;
    countdown_lbl_ = nullptr;
    zoom_pill_ = nullptr;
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

    const auto generation = s_preview_generation.load(std::memory_order_relaxed);
    if (s_preview_started.load(std::memory_order_acquire) != generation) {
        if (s_preview_failed.load(std::memory_order_acquire) == generation) {
            lv_timer_pause(timer);
            self->show_status("摄像头不可用", 0);
        }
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
    const bool signal_recovered = s_no_signal_ticks >= kNoSignalTicks;
    s_no_signal_ticks = 0;
    s_frames_shown++;

    if (s_frames_shown == 1) {
        BROOKESIA_LOGI("first frame shown (capture frames=%1%)", cap);
        self->show_status(nullptr, 0);
    } else if (signal_recovered && self->status_ &&
               strcmp(lv_label_get_text(self->status_), "摄像头无信号") == 0) {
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
    ai_agents_camera_pause_audio();
    /* Always evict transient LVGL image cache before DVP + HD pool allocation so PSRAM is contiguous. */
    lv_image_cache_drop(nullptr);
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
    camera_capture::set_fullscreen_crop(false);
    reset_zoom_state();
    /* Always start with voice shutter OFF on (re-)entering Camera. */
    set_rec_dot_active(false);
    stop_voice_wave_anim();
    cancel_voice_countdown(false);
    if (voice_rearm_timer_) {
        lv_timer_delete(voice_rearm_timer_);
        voice_rearm_timer_ = nullptr;
    }
    voice_listening_ = false;
    voice_restore_after_action_ = false;
    ai_agents_stop_camera_voice_shutter();
    update_voice_btn_ui();
    // A retained image is useful during the album transition but is not
    // evidence that the preview lease is still live or safe to capture.
    s_frames_shown = 0;
    s_last_capture_count = 0;
    s_no_signal_ticks = 0;
    s_last_y_begin = -1;
    s_last_y_end = -1;
    show_status(already_streaming ? nullptr : "正在打开摄像头...", 0);

    const auto generation = s_preview_generation.fetch_add(1, std::memory_order_relaxed) + 1;
    // Allocate the LVGL timer before acquiring the camera. Publish the
    // result to this timer instead of depending on a second queue post.
    if (!s_frame_timer) s_frame_timer = lv_timer_create(on_frame_timer, kFramePollMs, this);
    if (s_frame_timer) lv_timer_resume(s_frame_timer);
    if (!s_frame_timer || !display.send_camera_task([generation]() {
            if (generation != s_preview_generation.load(std::memory_order_relaxed)) {
                return;
            }
            const bool started = camera_capture::start();
            (started ? s_preview_started : s_preview_failed).store(generation, std::memory_order_release);
        })) {
        if (s_frame_timer) {
            lv_timer_delete(s_frame_timer);
            s_frame_timer = nullptr;
        }
        release_preview_lease(generation);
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
    release_preview_lease(generation);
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
    set_rec_dot_active(false);
    stop_voice_wave_anim();
    cancel_voice_countdown(false);
    if (voice_rearm_timer_) {
        lv_timer_delete(voice_rearm_timer_);
        voice_rearm_timer_ = nullptr;
    }
    voice_listening_ = false;
    voice_restore_after_action_ = false;
    ai_agents_stop_camera_voice_shutter();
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
    reset_zoom_state();
    const bool to_album = to_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album);
    // Release DVP buffers immediately on serial CAMERA_TASK_GROUP before Album starts
    // HW JPEG thumbnail decodes, preventing peak PSRAM overlap and heap fragmentation.
    release_preview_lease(generation, 0);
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
