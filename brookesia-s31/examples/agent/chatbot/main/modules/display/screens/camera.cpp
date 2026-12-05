/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <cstring>
#include <mutex>
#include <string>

#include "lvgl.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "private/utils.hpp"
#include "modules/display/display.hpp"
#include "modules/camera_capture.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/storage/storage_manager.hpp"
#include "modules/web/web_console.hpp"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <sys/stat.h>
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
constexpr uint32_t kFramePollMs = 15;                   /* Match LV_DEF_REFR_PERIOD=15 */
constexpr uint32_t kNoSignalTicks = 3000 / kFramePollMs;

/* Round-panel safe zone: centre (180,180), glass radius 180. Every control
   below stays cleanly framed along the circular bezel without crowding the preview. */
constexpr int kStatusOffsetY = 18;
constexpr int kStatusMaxWidth = 168;

constexpr int kRotateSize = 38;
constexpr int kRotateX = 252;
constexpr int kRotateY = 42;
constexpr int kShareX = kScreenSize - kRotateX - kRotateSize;
constexpr int kShareY = kRotateY;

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

constexpr const char *kOrientNames[4] = {"原图", "左右翻转", "上下翻转", "旋转180"};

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
int s_orientation = 1;   /* 0=none 1=mirror_x 2=mirror_y 3=180 */
bool s_is_active = false;
bool s_photo_review = false;
std::atomic<uint32_t> s_preview_generation{0};

std::atomic<bool> s_capture_busy{false};
std::atomic<bool> s_recording{false};
std::atomic<bool> s_record_worker_active{false};
lv_obj_t *s_video_btn = nullptr;
lv_obj_t *s_video_label = nullptr;
lv_obj_t *s_share_btn = nullptr;
lv_obj_t *s_share_label = nullptr;

void update_share_btn_ui()
{
    if (s_share_btn == nullptr || s_share_label == nullptr) {
        return;
    }
    const bool en = web::WebConsole::get_instance().is_stream_enabled();
    lv_obj_set_style_bg_color(s_share_btn, lv_color_hex(en ? watch_ui::C_GREEN : C_BTN), 0);
    lv_label_set_text(s_share_label, en ? "共享" : "私密");
}

void on_share_clicked(lv_event_t *event)
{
    auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
    auto &wc = web::WebConsole::get_instance();
    const bool next = !wc.is_stream_enabled();
    wc.set_stream_enabled(next);
    update_share_btn_ui();
    if (self != nullptr) {
        if (next) {
            const std::string ip = web::WebConsole::current_ip();
            std::string msg = ip.empty() ? "局域网共享已开" : ("共享: " + ip);
            self->show_status(msg.c_str(), 2200);
        } else {
            self->show_status("局域网共享已关", 1500);
        }
    }
}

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
};

void async_capture_task(void *arg)
{
    auto *args = static_cast<AsyncCaptureArgs *>(arg);
    ScreenCamera *self = args->self;
    uint16_t *fallback_preview = args->fallback_preview;
    const int fallback_w = args->fallback_w;
    const int fallback_h = args->fallback_h;
    delete args;

    /* Grab a native HD RGB565 frame (720x720 or 1280x720) from the capture loop;
       fall back to the copied preview frame if unavailable. */
    uint16_t *hd_buf = nullptr;
    int enc_w = 0;
    int enc_h = 0;
    const uint16_t *src = nullptr;
    if (camera_capture::capture_hd_snapshot(&hd_buf, &enc_w, &enc_h, 600) && hd_buf != nullptr) {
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
    Display::get_instance().send_display_task([self, msg]() {
        if (s_is_active && self != nullptr) {
            self->show_status(msg.c_str(), 1500);
        }
    });
}

/* Trigger non-blocking HD hardware JPEG capture on Core 0 (PSRAM stack) so LVGL never freezes. */
void on_capture_clicked(lv_event_t *event)
{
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

    auto *args = new AsyncCaptureArgs{self, fb_copy, kPhotoW, kPhotoH};
    /* Run on Core 0 (prio 5) with PSRAM stack so internal SRAM stays completely free. */
    if (xTaskCreatePinnedToCoreWithCaps(
            [](void *arg) {
                async_capture_task(arg);
                vTaskDeleteWithCaps(nullptr);
            }, "cam_save", 8192, args, 5, nullptr, 0,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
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

void async_record_task(void *arg)
{
    auto *self = static_cast<ScreenCamera *>(arg);
    const uint32_t generation = s_preview_generation.load(std::memory_order_relaxed);
    storage::SdAccess sd;
    const int idx = sd ? next_video_index() : 0;
    char path[96];
    snprintf(path, sizeof(path), "%s/rec_%04d.mjpg", storage::record_dir().c_str(), idx);
    const std::string partial_path = std::string(path) + ".part";
    FILE *f = sd ? fopen(partial_path.c_str(), "wb") : nullptr;
    uint16_t *frame_buf = f ? static_cast<uint16_t *>(heap_caps_aligned_alloc(
                                camera_capture::kFrameAlign, camera_capture::kFrameBytes, MALLOC_CAP_SPIRAM)) : nullptr;
    uint32_t frames_written = 0;
    bool write_ok = f != nullptr && frame_buf != nullptr;
    const int64_t t_start_us = esp_timer_get_time();
    int last_sec = -1;

    while (write_ok && storage::sd_ready() && s_recording.load(std::memory_order_acquire)) {
        const int64_t t_frame_us = esp_timer_get_time();
        bool copied = false;
        {
            std::lock_guard lock(s_view_buffer_mutex);
            if (s_view_buffer != nullptr) {
                memcpy(frame_buf, s_view_buffer, camera_capture::kFrameBytes);
                copied = true;
            }
        }
        if (copied) {
            uint8_t *jpg = nullptr;
            size_t jpg_size = 0;
            const bool encoded = hw_jpeg::encode_rgb565(frame_buf, kPhotoW, kPhotoH, 80, &jpg, &jpg_size);
            if (encoded && jpg != nullptr && jpg_size > 0) {
                write_ok = fwrite(jpg, 1, jpg_size, f) == jpg_size;
                if (write_ok) {
                    ++frames_written;
                }
            }
            heap_caps_free(jpg);
        }

        const int elapsed_sec = static_cast<int>((esp_timer_get_time() - t_start_us) / 1000000LL);
        if (elapsed_sec != last_sec) {
            last_sec = elapsed_sec;
            char rec_status[48];
            snprintf(rec_status, sizeof(rec_status), "REC %02d:%02d (%u帧)",
                     elapsed_sec / 60, elapsed_sec % 60, (unsigned)frames_written);
            Display::get_instance().send_display_task([self, generation, msg = std::string(rec_status)]() {
                if (s_is_active && s_recording.load() && generation == s_preview_generation.load() && self) {
                    self->show_status(msg.c_str(), 0);
                }
            });
        }
        const int64_t spent_ms = (esp_timer_get_time() - t_frame_us) / 1000LL;
        vTaskDelay(pdMS_TO_TICKS(spent_ms < 100 ? 100 - spent_ms : 5));
    }

    heap_caps_free(frame_buf);
    bool saved = false;
    if (f != nullptr) {
        const int closed = fclose(f);
        if (write_ok && closed == 0 && frames_written > 0 && storage::sd_ready()) {
            saved = rename(partial_path.c_str(), path) == 0;
        }
        if (!saved) {
            remove(partial_path.c_str());
        }
    }
    char done_msg[48] = "录像保存失败";
    if (saved) {
        snprintf(done_msg, sizeof(done_msg), "已存录像 rec_%04d (%u帧)", idx, (unsigned)frames_written);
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
    auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
    if (s_recording.load(std::memory_order_acquire)) {
        stop_recording_if_active();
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
    if (xTaskCreatePinnedToCoreWithCaps(
            [](void *arg) {
                async_record_task(arg);
                vTaskDeleteWithCaps(nullptr);
            }, "cam_rec", 8192, self, 4, nullptr, 0,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_recording.store(false, std::memory_order_release);
        s_record_worker_active.store(false, std::memory_order_release);
        update_video_btn_ui(false);
        if (self != nullptr) {
            self->show_status("录像启动失败", 1500);
        }
    }
}

void on_flip_clicked(lv_event_t *event)
{
    auto *self = static_cast<ScreenCamera *>(lv_event_get_user_data(event));
    s_orientation = (s_orientation + 1) & 3;
    camera_capture::set_orientation(s_orientation);
    ESP_LOGI(TAG, "camera orientation -> %s", kOrientNames[s_orientation]);
    if (self != nullptr) {
        self->show_status(kOrientNames[s_orientation], 1500);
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
        lv_timer_set_repeat_count(s_status_hide_timer, 1);
    }
}

void ScreenCamera::release_preview()
{
    s_is_active = false;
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

    /* Match camera_capture::kFrameAlign / kFrameBytes so zero-copy swap_frame()
       can exchange pointers safely with s_latest / s_staging. */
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
        if (!s_is_active || Display::get_instance().is_input_locked()) {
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

    lv_obj_t *share_btn = lv_button_create(root_);
    style_round_btn(share_btn, kRotateSize, kShareX, kShareY);
    lv_obj_add_event_cb(share_btn, on_share_clicked, LV_EVENT_CLICKED, this);
    lv_obj_t *share_label = lv_label_create(share_btn);
    lv_label_set_text(share_label, "共享");
    lv_obj_set_style_text_font(share_label, &font_ui_14, 0);
    lv_obj_set_style_text_color(share_label, lv_color_hex(C_TEXT), 0);
    lv_obj_center(share_label);
    s_share_btn = share_btn;
    s_share_label = share_label;
    update_share_btn_ui();

    lv_obj_t *rotate_btn = lv_button_create(root_);
    style_round_btn(rotate_btn, kRotateSize, kRotateX, kRotateY);
    lv_obj_add_event_cb(rotate_btn, on_flip_clicked, LV_EVENT_CLICKED, this);
    lv_obj_t *rotate_label = lv_label_create(rotate_btn);
    lv_label_set_text(rotate_label, "翻转");
    lv_obj_set_style_text_font(rotate_label, &font_ui_14, 0);
    lv_obj_set_style_text_color(rotate_label, lv_color_hex(C_TEXT), 0);
    lv_obj_center(rotate_label);

    lv_obj_t *album_btn = lv_button_create(root_);
    style_round_btn(album_btn, kSideBtnSize, kAlbumBtnX, kAlbumBtnY);
    lv_obj_add_event_cb(album_btn, [](lv_event_t *event) {
        (void)event;
        Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlbum));
    }, LV_EVENT_CLICKED, this);
    lv_obj_t *album_label = lv_label_create(album_btn);
    lv_label_set_text(album_label, WI_PICTURES);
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
    lv_obj_add_event_cb(video_btn, on_video_clicked, LV_EVENT_CLICKED, this);
    lv_obj_t *video_label = lv_label_create(video_btn);
    lv_label_set_text(video_label, "录像");
    lv_obj_set_style_text_font(video_label, &font_ui_14, 0);
    lv_obj_set_style_text_color(video_label, lv_color_hex(C_TEXT), 0);
    lv_obj_center(video_label);
    s_video_btn = video_btn;
    s_video_label = video_label;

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


    camera_capture::set_orientation(s_orientation);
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
            swapped = camera_capture::swap_frame(&s_view_buffer, &y_begin, &y_end);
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
                                   camera_capture::is_running();
    if (!already_streaming) {
        std::lock_guard lock(s_view_buffer_mutex);
        memset(s_view_buffer, 0, camera_capture::kFrameBytes);
    }
    s_frame_dsc.data = reinterpret_cast<const uint8_t *>(s_view_buffer);
    lv_image_set_src(image_, &s_frame_dsc);
    lv_obj_invalidate(image_);

    lv_screen_load(root_);
    update_share_btn_ui();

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
    s_orientation = camera_capture::orientation();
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
    }
    lv_obj_invalidate(image_);
    show_status(nullptr, 0);
    auto &display = Display::get_instance();
    display.send_camera_task(camera_capture::stop);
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
    /* Keep the DVP stream warm while browsing Album so returning Album -> Camera
       is 0 ms instant with zero white-screen or I2C re-init delay. */
    if (to_state != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album) &&
            !Display::get_instance().send_camera_task(camera_capture::stop)) {
        camera_capture::stop();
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
