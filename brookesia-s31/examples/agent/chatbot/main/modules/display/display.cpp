/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <algorithm>
#include <array>
#include <cstdint>
#include <new>
#include <optional>
#include <string>
#include <vector>
#include "boost/json/array.hpp"
#include "boost/json/object.hpp"
#include "boost/json/value.hpp"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "esp_timer.h"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "private/utils.hpp"
#include "brookesia/lib_utils.hpp"
#include "brookesia/service_helper.hpp"
#include "brookesia/service_display/service_display.hpp"
#include "brookesia/expression_emote.hpp"
#include "brookesia/expression_emote/packed_animation.hpp"
#include "brookesia/gui_lvgl.hpp"
#include "screens/settings.hpp"
#include "screens/control_center.hpp"
#include "screens/notifications.hpp"
#include "screens/minus_one.hpp"
#include "screens/alarm_weather.hpp"
#include "screens/launcher.hpp"
#include "screens/camera.hpp"
#include "screens/album.hpp"
#include "screens/wifi_list.hpp"
#include "screens/wifi_setup.hpp"
#include "screens/emote.hpp"
#include "screens/apps_extra.hpp"
#include "screens/memo_woodfish.hpp"
#include "screens/netease.hpp"
#include "screens/files.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/media/music_session.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/wifi_provisioning.hpp"
#include "esp_heap_caps.h"
#ifdef VOCAT_BOOT_UNPACKED_BYTES
#include "miniz.h"
#endif

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern "C" bool brookesia_emote_get_frozen_frame(const uint8_t **data, uint32_t *w, uint32_t *h);

namespace {
constexpr int kFollowNotificationContent = 10;
}

static void memchk(const char *stage)
{
    ESP_LOGI("MEMCHK", "%s: psram free=%u", stage, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
#include "display.hpp"

using namespace esp_brookesia;

void ai_agents_set_conversation_enabled(bool enabled);
void ai_agents_sleep_after_navigation();
using EmoteHelper = service::helper::ExpressionEmote;
using DisplayHelper = service::helper::Display;
using VideoHelper = service::helper::Video;
using AgentHelper = service::helper::AgentManager;
using LvglDisplaySource = gui::lvgl::DisplaySource;

#if VOCAT_CANVAS_ANIMATIONS
extern const uint8_t vocat_boot_start[] asm("_binary_vocat_boot_frames_bin_start");
extern const uint8_t vocat_boot_end[] asm("_binary_vocat_boot_frames_bin_end");
extern const uint8_t vocat_music_start[] asm("_binary_vocat_music_frames_bin_start");
extern const uint8_t vocat_music_end[] asm("_binary_vocat_music_frames_bin_end");
#endif

struct Display::BootFrames {
    static constexpr unsigned SharedFrames = 48;
    static constexpr unsigned TailFrames = 8;
    static constexpr unsigned TimelineFrames = SharedFrames + TailFrames;
    static constexpr std::array<const char *, 3> Faces{"neutral", "idle", "sleepy"};
    expression::PackedAnimation clip;
    uint8_t *asset_copy = nullptr;
    uint16_t *pixels = nullptr;
    lv_image_dsc_t descriptor{};
    lv_obj_t *image = nullptr;
    lv_timer_t *timer = nullptr;
    int64_t visible_us = 0;
    int64_t last_frame_visible_us = 0;
    unsigned frame = 0;
    unsigned presented = 1;
    expression::Emote::BootFace face = expression::Emote::BootFace::Neutral;

    ~BootFrames()
    {
        if (timer) lv_timer_delete(timer);
        clip.release_workspace();
        heap_caps_free(pixels);
        heap_caps_free(asset_copy);
    }
};

#define UI_DEBUG_SHOT 0

namespace {

constexpr uint32_t LOAD_ASSETS_TIMEOUT_MS = 10000;
constexpr uint32_t DISPLAY_SERVICE_TIMEOUT_MS = 1000;
constexpr uint32_t TRANSITION_INPUT_LOCK_MS = 80;
constexpr int TAP_SLOP_PX = 10;
constexpr const char *CAMERA_TASK_GROUP = "CameraCapture";
constexpr const char *STORAGE_TASK_GROUP = "StorageIO";

SemaphoreHandle_t opening_frames_done()
{
    static StaticSemaphore_t storage;
    static const auto signal = xSemaphoreCreateBinaryStatic(&storage);
    return signal;
}

constexpr bool exceeded_tap_slop(int dx, int dy)
{
    return dx * dx + dy * dy > TAP_SLOP_PX * TAP_SLOP_PX;
}

static_assert(!exceeded_tap_slop(6, 8));
static_assert(exceeded_tap_slop(8, 8));

} // namespace

bool Display::prepare_startup()
{
    if (startup_prepared_) return true;
    memchk("display svc start");
    BROOKESIA_CHECK_FALSE_RETURN(start_display_service(), false, "Failed to start display service");
    memchk("display svc done");

    BROOKESIA_CHECK_FALSE_RETURN(start_lvgl_display_source(), false, "Failed to start LVGL");
    memchk("lvgl done");
    startup_prepared_ = true;
    boot_splash_active_.store(true);
    boot_lvgl_active_ = DisplayHelper::call_function_sync(
        DisplayHelper::FunctionId::SetActiveSourceRole,
        std::string(), std::string(gui::lvgl::DISPLAY_SOURCE_ROLE), service::helper::Timeout(1000)
    ).has_value();
    if (boot_lvgl_active_ && esp_lv_adapter_lock(1000) == ESP_OK) {
        start_canvas_boot_splash();
        esp_lv_adapter_unlock();
    }
    return true;
}

bool Display::start(const Config &config)
{
    BROOKESIA_LOG_TRACE_GUARD();
    BROOKESIA_CHECK_NULL_RETURN(config.task_scheduler, false, "Task scheduler is null");
    BROOKESIA_CHECK_FALSE_RETURN(prepare_startup(), false, "Failed to prepare display");
    task_scheduler_ = config.task_scheduler;
    gesture_data_ = config.gesture_data;
    BROOKESIA_CHECK_FALSE_RETURN(
        task_scheduler_->configure_group(CAMERA_TASK_GROUP, {.enable_serial_execution = true}), false,
        "Failed to configure camera task group");
    BROOKESIA_CHECK_FALSE_RETURN(
        task_scheduler_->configure_group(STORAGE_TASK_GROUP, {.enable_serial_execution = true}), false,
        "Failed to configure storage task group"
    );

    // Page constructors hold the LVGL lock while building widgets and querying services,
    // and loading the ~2 MB anim_icon partition reads Flash synchronously (stalling XIP cache).
    // Let the opening animation finish drawing cleanly before running either.
    if (boot_frames_ && xSemaphoreTake(opening_frames_done(), pdMS_TO_TICKS(3200)) != pdTRUE) {
        ESP_LOGW("Display", "Opening animation timed out before UI setup");
    }

    expression_assets_ready_ = start_expression_emote_assets();
    const bool components_ok = config.factory_components_present;
    factory_warning_pending_.store(!expression_assets_ready_ || !components_ok);
    if (factory_warning_pending_.load()) {
        ESP_LOGW("Display", "Incomplete factory image: recovery/resources=%d, expression=%d",
                 components_ok, expression_assets_ready_);
        watch_alarm::AlarmManager::get_instance().push_notification(
            "系统组件不完整", "请从 vocat.yqreal.top 下载完整出厂包后重新刷机", "系统");
    }
    memchk("emote assets done");
    /* Configure Display::TASK_GROUP_NAME (with esp_lv_adapter_lock) BEFORE touching LVGL objects */
    BROOKESIA_CHECK_FALSE_RETURN(start_ui_state_machine(), false, "Failed to start UI state machine");

    // Start gesture detection
    BROOKESIA_CHECK_FALSE_RETURN(start_gesture(), false, "Failed to start gesture");

    send_display_task([this]() {
        boot_ui_ready_ = true;
        if (boot_lvgl_active_) {
            start_boot_splash();
        } else {
            ESP_LOGW("Display", "LVGL unavailable for opening, proceeding to the home screen");
            finish_boot_splash();
        }
    });

    /* Recover if the opening could not complete after the UI became ready. */
    task_scheduler_->post_delayed([this]() {
        if (boot_splash_active_.load(std::memory_order_acquire)) {
            ESP_LOGW("Display", "Boot splash watchdog forcing exit to Emote");
            send_display_task([this]() {
                finish_boot_splash();
            });
        }
    }, 3600);

#if UI_DEBUG_SHOT
    auto debug_launcher_task = [this]() {
        ui_state_machine_->trigger_action("ScrollLeft");
    };
    task_scheduler_->post_delayed(debug_launcher_task, 8000);
#endif

    return true;
}

void Display::start_boot_splash()
{
    if (boot_overlay_ != nullptr) {
        return;
    }
    if (start_canvas_boot_splash()) return;
    lv_obj_t *top = lv_layer_top();
    if (top == nullptr) {
        finish_boot_splash();
        return;
    }

    /* Ensure underlying active screen is pure obsidian black too */
    if (lv_obj_t *scr = lv_screen_active(); scr != nullptr) {
        lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    }

    boot_overlay_ = lv_obj_create(top);
    lv_obj_remove_style_all(boot_overlay_);
    lv_obj_set_size(boot_overlay_, 360, 360);
    lv_obj_set_pos(boot_overlay_, 0, 0);
    lv_obj_set_style_bg_color(boot_overlay_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(boot_overlay_, LV_OPA_COVER, 0);
    lv_obj_add_flag(boot_overlay_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(boot_overlay_, LV_OBJ_FLAG_SCROLLABLE);

    /* Animated inner stage container (faded smoothly to black at exit) */
    boot_stage_ = lv_obj_create(boot_overlay_);
    lv_obj_remove_style_all(boot_stage_);
    lv_obj_set_size(boot_stage_, 360, 360);
    lv_obj_set_pos(boot_stage_, 0, 0);
    lv_obj_remove_flag(boot_stage_, LV_OBJ_FLAG_SCROLLABLE);

    const auto &th = watch_ui::theme();

    /* 1. Sculptural concentric solid backdrop disc (replaces thin wireframe rings) */
    lv_obj_t *glow_disc = lv_obj_create(boot_stage_);
    lv_obj_remove_style_all(glow_disc);
    lv_obj_set_size(glow_disc, 268, 268);
    lv_obj_center(glow_disc);
    lv_obj_set_style_radius(glow_disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(glow_disc, lv_color_hex(0x081728), 0);
    lv_obj_set_style_bg_opa(glow_disc, LV_OPA_COVER, 0);
    lv_obj_set_style_transform_pivot_x(glow_disc, 134, 0);
    lv_obj_set_style_transform_pivot_y(glow_disc, 134, 0);
    lv_obj_set_style_transform_scale(glow_disc, 24, 0);
    lv_obj_remove_flag(glow_disc, LV_OBJ_FLAG_SCROLLABLE);

    lv_anim_t a_disc;
    lv_anim_init(&a_disc);
    lv_anim_set_var(&a_disc, glow_disc);
    lv_anim_set_exec_cb(&a_disc, [](void *obj, int32_t v) {
        lv_obj_set_style_transform_scale(static_cast<lv_obj_t *>(obj), v, 0);
    });
    lv_anim_set_values(&a_disc, 24, 256);
    lv_anim_set_delay(&a_disc, 80);
    lv_anim_set_duration(&a_disc, 560);
    lv_anim_set_path_cb(&a_disc, lv_anim_path_overshoot);
    lv_anim_start(&a_disc);

    /* 2. Solid High-Contrast Cat Mascot Medallion (bright solid accent disc + crisp solid white cat + expressive eyes) */
    lv_obj_t *emblem = lv_obj_create(boot_stage_);
    lv_obj_remove_style_all(emblem);
    lv_obj_set_size(emblem, 112, 112);
    lv_obj_align(emblem, LV_ALIGN_CENTER, 0, 0);
    lv_obj_remove_flag(emblem, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_transform_pivot_x(emblem, 56, 0);
    lv_obj_set_style_transform_pivot_y(emblem, 56, 0);
    lv_obj_set_style_transform_scale(emblem, 32, 0);
    lv_obj_set_style_opa(emblem, LV_OPA_TRANSP, 0);

    /* Solid luminous circular badge backing */
    lv_obj_t *badge = lv_obj_create(emblem);
    lv_obj_remove_style_all(badge);
    lv_obj_set_size(badge, 108, 108);
    lv_obj_center(badge);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(th.accent), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(badge, 4, 0);
    lv_obj_set_style_border_color(badge, lv_color_hex(0x091A2E), 0);
    lv_obj_set_style_border_opa(badge, LV_OPA_COVER, 0);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);

    /* Solid pure-white sculpted cat ears + inner ear accents */
    auto make_ear = [&](int x, int rot10) {
        lv_obj_t *ear = lv_obj_create(emblem);
        lv_obj_remove_style_all(ear);
        lv_obj_set_size(ear, 24, 28);
        lv_obj_set_pos(ear, x, 14);
        lv_obj_set_style_radius(ear, 9, 0);
        lv_obj_set_style_bg_color(ear, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(ear, LV_OPA_COVER, 0);
        lv_obj_set_style_transform_pivot_x(ear, 12, 0);
        lv_obj_set_style_transform_pivot_y(ear, 14, 0);
        lv_obj_set_style_transform_rotation(ear, rot10, 0);
        lv_obj_remove_flag(ear, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *inner_ear = lv_obj_create(ear);
        lv_obj_remove_style_all(inner_ear);
        lv_obj_set_size(inner_ear, 10, 12);
        lv_obj_align(inner_ear, LV_ALIGN_CENTER, 0, 1);
        lv_obj_set_style_radius(inner_ear, 4, 0);
        lv_obj_set_style_bg_color(inner_ear, lv_color_hex(0xFF7A96), 0);
        lv_obj_set_style_bg_opa(inner_ear, LV_OPA_COVER, 0);
    };
    make_ear(21, -240);
    make_ear(67, 240);

    /* Solid pure-white rounded cat head */
    lv_obj_t *head = lv_obj_create(emblem);
    lv_obj_remove_style_all(head);
    lv_obj_set_size(head, 74, 62);
    lv_obj_align(head, LV_ALIGN_CENTER, 0, 10);
    lv_obj_set_style_radius(head, 28, 0);
    lv_obj_set_style_bg_color(head, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
    lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE);

    /* Expressive solid dark eyes with white catchlight highlights */
    auto make_eye = [&](int dx) -> lv_obj_t * {
        lv_obj_t *eye = lv_obj_create(head);
        lv_obj_remove_style_all(eye);
        lv_obj_set_size(eye, 10, 18);
        lv_obj_align(eye, LV_ALIGN_CENTER, dx, -1);
        lv_obj_set_style_radius(eye, 5, 0);
        lv_obj_set_style_bg_color(eye, lv_color_hex(0x071322), 0);
        lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
        lv_obj_remove_flag(eye, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *glint = lv_obj_create(eye);
        lv_obj_remove_style_all(glint);
        lv_obj_set_size(glint, 3, 4);
        lv_obj_align(glint, LV_ALIGN_TOP_LEFT, 2, 3);
        lv_obj_set_style_radius(glint, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(glint, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(glint, LV_OPA_COVER, 0);
        return eye;
    };
    lv_obj_t *eye_l = make_eye(-13);
    lv_obj_t *eye_r = make_eye(13);

    /* Rosy cheeks + solid nose/smile pill */
    auto make_cheek = [&](int dx) {
        lv_obj_t *ck = lv_obj_create(head);
        lv_obj_remove_style_all(ck);
        lv_obj_set_size(ck, 11, 6);
        lv_obj_align(ck, LV_ALIGN_CENTER, dx, 11);
        lv_obj_set_style_radius(ck, 3, 0);
        lv_obj_set_style_bg_color(ck, lv_color_hex(0xFF8AA4), 0);
        lv_obj_set_style_bg_opa(ck, 190, 0);
    };
    make_cheek(-22);
    make_cheek(22);

    lv_obj_t *nose = lv_obj_create(head);
    lv_obj_remove_style_all(nose);
    lv_obj_set_size(nose, 10, 5);
    lv_obj_align(nose, LV_ALIGN_CENTER, 0, 10);
    lv_obj_set_style_radius(nose, 3, 0);
    lv_obj_set_style_bg_color(nose, lv_color_hex(0xFF6B8B), 0);
    lv_obj_set_style_bg_opa(nose, LV_OPA_COVER, 0);

    /* Spring-pop mascot into center, lift gracefully to stage title, then playful wake-up blink */
    lv_anim_t a_eopa;
    lv_anim_init(&a_eopa);
    lv_anim_set_var(&a_eopa, emblem);
    lv_anim_set_exec_cb(&a_eopa, [](void *obj, int32_t v) {
        lv_obj_set_style_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(v), 0);
    });
    lv_anim_set_values(&a_eopa, 0, LV_OPA_COVER);
    lv_anim_set_delay(&a_eopa, 130);
    lv_anim_set_duration(&a_eopa, 260);
    lv_anim_start(&a_eopa);

    lv_anim_t a_escale;
    lv_anim_init(&a_escale);
    lv_anim_set_var(&a_escale, emblem);
    lv_anim_set_exec_cb(&a_escale, [](void *obj, int32_t v) {
        lv_obj_set_style_transform_scale(static_cast<lv_obj_t *>(obj), v, 0);
    });
    lv_anim_set_values(&a_escale, 32, 256);
    lv_anim_set_delay(&a_escale, 130);
    lv_anim_set_duration(&a_escale, 460);
    lv_anim_set_path_cb(&a_escale, lv_anim_path_overshoot);
    lv_anim_start(&a_escale);

    lv_anim_t a_elift;
    lv_anim_init(&a_elift);
    lv_anim_set_var(&a_elift, emblem);
    lv_anim_set_exec_cb(&a_elift, [](void *obj, int32_t v) {
        lv_obj_align(static_cast<lv_obj_t *>(obj), LV_ALIGN_CENTER, 0, v);
    });
    lv_anim_set_values(&a_elift, 0, -64);
    lv_anim_set_delay(&a_elift, 640);
    lv_anim_set_duration(&a_elift, 440);
    lv_anim_set_path_cb(&a_elift, lv_anim_path_ease_out);
    lv_anim_start(&a_elift);

    /* Two playful lively blinks: first on lift arrival, second before waking into Emote */
    for (lv_obj_t *eye : {eye_l, eye_r}) {
        lv_anim_t a_blink;
        lv_anim_init(&a_blink);
        lv_anim_set_var(&a_blink, eye);
        lv_anim_set_exec_cb(&a_blink, [](void *obj, int32_t v) {
            lv_obj_set_height(static_cast<lv_obj_t *>(obj), v);
        });
        lv_anim_set_values(&a_blink, 18, 3);
        lv_anim_set_delay(&a_blink, 1140);
        lv_anim_set_duration(&a_blink, 85);
        lv_anim_set_playback_duration(&a_blink, 105);
        lv_anim_set_repeat_delay(&a_blink, 360);
        lv_anim_set_repeat_count(&a_blink, 2);
        lv_anim_start(&a_blink);
    }

    /* 4. Brand Typography & Solid Capsule Version Pill (replaces thin line) */
    lv_obj_t *title = lv_label_create(boot_stage_);
    lv_obj_set_style_text_font(title, &font_ui_28, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(title, "ESP32-S31 喵伴");
    lv_obj_align(title, LV_ALIGN_CENTER, 0, 34);
    lv_obj_set_style_opa(title, LV_OPA_TRANSP, 0);

    lv_anim_t a_topa;
    lv_anim_init(&a_topa);
    lv_anim_set_var(&a_topa, title);
    lv_anim_set_exec_cb(&a_topa, [](void *obj, int32_t v) {
        lv_obj_set_style_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(v), 0);
    });
    lv_anim_set_values(&a_topa, 0, LV_OPA_COVER);
    lv_anim_set_delay(&a_topa, 760);
    lv_anim_set_duration(&a_topa, 400);
    lv_anim_start(&a_topa);

    lv_anim_t a_ty;
    lv_anim_init(&a_ty);
    lv_anim_set_var(&a_ty, title);
    lv_anim_set_exec_cb(&a_ty, [](void *obj, int32_t v) {
        lv_obj_align(static_cast<lv_obj_t *>(obj), LV_ALIGN_CENTER, 0, v);
    });
    lv_anim_set_values(&a_ty, 34, 18);
    lv_anim_set_delay(&a_ty, 760);
    lv_anim_set_duration(&a_ty, 420);
    lv_anim_set_path_cb(&a_ty, lv_anim_path_ease_out);
    lv_anim_start(&a_ty);

    lv_obj_t *sub = lv_label_create(boot_stage_);
    lv_obj_set_style_text_font(sub, &font_ui_14, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(th.accent), 0);
    lv_label_set_text(sub, "AI 桌面萌宠伙伴");
    lv_obj_align(sub, LV_ALIGN_CENTER, 0, 50);
    lv_obj_set_style_opa(sub, LV_OPA_TRANSP, 0);

    lv_anim_t a_sopa;
    lv_anim_init(&a_sopa);
    lv_anim_set_var(&a_sopa, sub);
    lv_anim_set_exec_cb(&a_sopa, [](void *obj, int32_t v) {
        lv_obj_set_style_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(v), 0);
    });
    lv_anim_set_values(&a_sopa, 0, LV_OPA_COVER);
    lv_anim_set_delay(&a_sopa, 920);
    lv_anim_set_duration(&a_sopa, 380);
    lv_anim_start(&a_sopa);

    /* Solid dark-slate capsule pill for author + version (high contrast, zero thin wireframe box) */
    lv_obj_t *pill = lv_obj_create(boot_stage_);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, 178, 28);
    lv_obj_align(pill, LV_ALIGN_CENTER, 0, 96);
    lv_obj_set_style_radius(pill, 14, 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x13263E), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_opa(pill, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *pill_dot = lv_obj_create(pill);
    lv_obj_remove_style_all(pill_dot);
    lv_obj_set_size(pill_dot, 7, 7);
    lv_obj_align(pill_dot, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_set_style_radius(pill_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill_dot, lv_color_hex(th.accent), 0);
    lv_obj_set_style_bg_opa(pill_dot, LV_OPA_COVER, 0);

    lv_obj_t *pill_lbl = lv_label_create(pill);
    lv_obj_set_style_text_font(pill_lbl, &font_ui_14, 0);
    lv_obj_set_style_text_color(pill_lbl, lv_color_hex(0xDCE8F8), 0);
    const std::string ver_str = "by guok0324 · v" + watch_config::firmware_version();
    lv_label_set_text(pill_lbl, ver_str.c_str());
    lv_obj_align(pill_lbl, LV_ALIGN_CENTER, 6, 0);

    lv_anim_t a_popa;
    lv_anim_init(&a_popa);
    lv_anim_set_var(&a_popa, pill);
    lv_anim_set_exec_cb(&a_popa, [](void *obj, int32_t v) {
        lv_obj_set_style_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(v), 0);
    });
    lv_anim_set_values(&a_popa, 0, LV_OPA_COVER);
    lv_anim_set_delay(&a_popa, 1080);
    lv_anim_set_duration(&a_popa, 380);
    lv_anim_start(&a_popa);

    lv_anim_t a_py;
    lv_anim_init(&a_py);
    lv_anim_set_var(&a_py, pill);
    lv_anim_set_exec_cb(&a_py, [](void *obj, int32_t v) {
        lv_obj_align(static_cast<lv_obj_t *>(obj), LV_ALIGN_CENTER, 0, v);
    });
    lv_anim_set_values(&a_py, 96, 86);
    lv_anim_set_delay(&a_py, 1080);
    lv_anim_set_duration(&a_py, 380);
    lv_anim_set_path_cb(&a_py, lv_anim_path_ease_out);
    lv_anim_start(&a_py);

    /* Fade stage cleanly to black at 2220ms, then hand over display to Emote at 2580ms via TaskScheduler */
    lv_anim_t a_exit;
    lv_anim_init(&a_exit);
    lv_anim_set_var(&a_exit, boot_stage_);
    lv_anim_set_exec_cb(&a_exit, [](void *obj, int32_t v) {
        lv_obj_set_style_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(v), 0);
    });
    lv_anim_set_values(&a_exit, LV_OPA_COVER, 0);
    lv_anim_set_delay(&a_exit, 2220);
    lv_anim_set_duration(&a_exit, 300);
    lv_anim_start(&a_exit);

    light_first_frame();
    if (task_scheduler_) {
        task_scheduler_->post_delayed([this]() {
            send_display_task([this]() {
                finish_boot_splash();
            });
        }, 2580);
    } else {
        finish_boot_splash();
    }
}

bool Display::start_canvas_boot_splash()
{
#if VOCAT_CANVAS_ANIMATIONS
    auto frames = std::unique_ptr<BootFrames>(new (std::nothrow) BootFrames);
    if (!frames) return false;
#ifdef VOCAT_BOOT_UNPACKED_BYTES
    constexpr size_t boot_asset_bytes = VOCAT_BOOT_UNPACKED_BYTES;
    frames->asset_copy = static_cast<uint8_t *>(heap_caps_malloc(boot_asset_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto *inflate = static_cast<tinfl_decompressor *>(heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM));
    if (!frames->asset_copy || !inflate) {
        heap_caps_free(inflate);
        return false;
    }
    tinfl_init(inflate);
    size_t input = vocat_boot_end - vocat_boot_start, output = boot_asset_bytes;
    const auto status = tinfl_decompress(inflate, vocat_boot_start, &input, frames->asset_copy, frames->asset_copy, &output,
                                         TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    heap_caps_free(inflate);
    if (status != TINFL_STATUS_DONE || output != boot_asset_bytes) {
        ESP_LOGW("Display", "Opening animation could not be unpacked");
        return false;
    }
    const std::span<const uint8_t> boot_src{frames->asset_copy, boot_asset_bytes};
#else
    const size_t boot_asset_bytes = static_cast<size_t>(vocat_boot_end - vocat_boot_start);
    std::span<const uint8_t> boot_src{vocat_boot_start, vocat_boot_end};
    if (boot_asset_bytes > 0) {
        // Stage opening asset into temporary PSRAM so boot NVS/Flash/mmap activity never stalls Flash XIP reads.
        frames->asset_copy = static_cast<uint8_t *>(heap_caps_malloc(boot_asset_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (frames->asset_copy != nullptr) {
            std::memcpy(frames->asset_copy, vocat_boot_start, boot_asset_bytes);
            boot_src = {frames->asset_copy, boot_asset_bytes};
        }
    }
#endif
    if (!frames->clip.set_source(boot_src) ||
            frames->clip.width() != 360 || frames->clip.height() != 360 ||
            frames->clip.frame_count() != BootFrames::SharedFrames + BootFrames::Faces.size() * BootFrames::TailFrames) {
        ESP_LOGW("Display", "Opening animation asset unavailable or invalid");
        return false;
    }
    constexpr size_t Pixels = 360 * 360;
    frames->pixels = static_cast<uint16_t *>(heap_caps_aligned_alloc(64, Pixels * sizeof(uint16_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!frames->pixels || !frames->clip.decode(0, {frames->pixels, Pixels})) {
        ESP_LOGW("Display", "Opening animation could not decode its first frame");
        return false;
    }

    boot_overlay_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(boot_overlay_);
    lv_obj_set_size(boot_overlay_, 360, 360);
    lv_obj_set_pos(boot_overlay_, 0, 0);
    lv_obj_set_style_bg_color(boot_overlay_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(boot_overlay_, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(boot_overlay_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(boot_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    frames->descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
    frames->descriptor.header.cf = LV_COLOR_FORMAT_RGB565;
    frames->descriptor.header.w = 360;
    frames->descriptor.header.h = 360;
    frames->descriptor.header.stride = 360 * sizeof(uint16_t);
    frames->descriptor.data_size = Pixels * sizeof(uint16_t);
    frames->descriptor.data = reinterpret_cast<const uint8_t *>(frames->pixels);
    frames->image = lv_image_create(boot_overlay_);
    lv_image_set_src(frames->image, &frames->descriptor);
    lv_obj_center(frames->image);
    frames->timer = lv_timer_create([](lv_timer_t *timer) {
        static_cast<Display *>(lv_timer_get_user_data(timer))->update_canvas_boot_splash();
    }, 10, this);
    if (!frames->timer) {
        lv_obj_delete(boot_overlay_);
        boot_overlay_ = nullptr;
        return false;
    }
    boot_frames_ = frames.release();
    if (!light_first_frame()) {
        remove_boot_splash();
        return false;
    }
    boot_frames_->visible_us = esp_timer_get_time();
    constexpr auto InternalHeap = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI("Display", "VoCat opening started, internal heap free=%u total=%u largest=%u",
             (unsigned)heap_caps_get_free_size(InternalHeap), (unsigned)heap_caps_get_total_size(InternalHeap),
             (unsigned)heap_caps_get_largest_free_block(InternalHeap));
    return true;
#else
    return false;
#endif
}

bool Display::light_first_frame()
{
    if (boot_backlight_on_.load()) return true;
    if (!LvglDisplaySource::get_instance().refresh_sync()) {
        ESP_LOGW("Display", "Opening frame transfer incomplete; keeping backlight off");
        return false;
    }
    const auto backlight = DisplayHelper::call_function_sync(
        DisplayHelper::FunctionId::SetBacklightOnOff, display_output_id_, true, service::helper::Timeout(500));
    if (!backlight) return false;
    boot_backlight_on_.store(true);
    ESP_LOGI("Display", "Opening frame sent to panel; backlight on");
    return true;
}

void Display::update_canvas_boot_splash()
{
    auto &frames = *boot_frames_;
    const auto now = esp_timer_get_time();
    constexpr int64_t FrameUs = 50000;
    if (frames.last_frame_visible_us) {
        if (boot_ui_ready_ && now - frames.last_frame_visible_us >= FrameUs) {
            ESP_LOGI("Display", "VoCat opening displayed %u/%u frames, %s held before handoff",
                     frames.presented, BootFrames::TimelineFrames, BootFrames::Faces[static_cast<unsigned>(frames.face)]);
            finish_boot_splash();
        }
        return;
    }
    const unsigned last = BootFrames::TimelineFrames - 1;
    const auto index = static_cast<unsigned>(std::min<int64_t>((now - frames.visible_us) / FrameUs, last));
    if (index == frames.frame) return;
    if (frames.frame < BootFrames::SharedFrames && index >= BootFrames::SharedFrames) {
        frames.face = expression::Emote::get_instance().boot_face();
    }
    const unsigned asset_index = index < BootFrames::SharedFrames ? index :
        index + static_cast<unsigned>(frames.face) * BootFrames::TailFrames;
    if (!frames.clip.decode(asset_index, {frames.pixels, 360 * 360})) {
        ESP_LOGW("Display", "VoCat opening frame decode failed");
        xSemaphoreGive(opening_frames_done());
        if (boot_ui_ready_) finish_boot_splash();
        else lv_timer_pause(frames.timer);
        return;
    }
    frames.frame = index;
    ++frames.presented;
    lv_obj_invalidate(frames.image);
    if (index == last) {
        if (!LvglDisplaySource::get_instance().refresh_sync()) {
            ESP_LOGW("Display", "Final opening frame transfer incomplete");
        }
        frames.last_frame_visible_us = esp_timer_get_time();
        xSemaphoreGive(opening_frames_done());
    }
}

void Display::remove_boot_splash()
{
    if (boot_overlay_) {
        lv_obj_delete(boot_overlay_);
        boot_overlay_ = nullptr;
        boot_stage_ = nullptr;
    }
    if (boot_frames_) lv_image_cache_drop(&boot_frames_->descriptor);
    delete boot_frames_;
    boot_frames_ = nullptr;
}

void Display::finish_boot_splash()
{
    if (!boot_splash_active_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    const bool canvas = boot_frames_ != nullptr;
    if (canvas) lv_timer_pause(boot_frames_->timer);
    if (boot_lvgl_active_ && !boot_backlight_on_.load()) {
        light_first_frame();
    }
    if (factory_warning_pending_.load()) {
        remove_boot_splash();
        force_lvgl_overlay(true);
        show_factory_warning();
        return;
    }
    const auto target = static_cast<DrawSource>(deferred_post_boot_source_.load(std::memory_order_acquire));
    ESP_LOGI("Display", "Boot splash finished -> activating source=%d", static_cast<int>(target));
    if (canvas && target == DrawSource::Emote && EmoteHelper::is_available()) {
        const auto shown_face = boot_frames_->face;
        const auto requested_face = expression::Emote::get_instance().boot_face();
        (void)EmoteHelper::call_function_sync(EmoteHelper::FunctionId::SetEmoji,
            BootFrames::Faces[static_cast<unsigned>(shown_face)], service::helper::Timeout(350));
        boot_handoff_pending_.store(true);
        auto complete = [this, shown_face, requested_face]() {
            if (!boot_handoff_pending_.exchange(false)) return;
            remove_boot_splash();
            WifiProvisioning::get_instance().show_first_setup_if_needed();
            if (requested_face != shown_face) {
                task_scheduler_->post_delayed([this, shown_face, requested_face]() {
                    if (current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) &&
                            expression::Emote::get_instance().boot_face() == shown_face) {
                        EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji,
                            BootFrames::Faces[static_cast<unsigned>(requested_face)]);
                    }
                }, 200);
            }
        };
        if (set_active_source_role(target, complete)) {
            task_scheduler_->post_delayed([this, complete]() { send_display_task(complete); }, 500);
            return;
        }
        boot_handoff_pending_.store(false);
    }
    remove_boot_splash();
    set_active_source_role(target);
    if (target == DrawSource::Emote && EmoteHelper::is_available()) {
        EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "neutral");
    }
    WifiProvisioning::get_instance().show_first_setup_if_needed();
}

void Display::show_factory_warning()
{
    auto *top = lv_layer_top();
    if (!top) {
        factory_warning_pending_.store(false);
        WifiProvisioning::get_instance().show_first_setup_if_needed();
        return;
    }
    auto *overlay = lv_obj_create(top);
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x080F18), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);

    auto *title = lv_label_create(overlay);
    lv_label_set_text(title, "系统组件不完整");
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFD37C), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 79);

    auto *body = lv_label_create(overlay);
    lv_obj_set_width(body, 240);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_label_set_text(body, "请下载完整出厂包并重新刷机\nvocat.yqreal.top\n本次可先继续使用");
    lv_obj_set_style_text_font(body, &font_ui_14, 0);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(body, lv_color_hex(0xE2EAF3), 0);
    lv_obj_set_style_text_line_space(body, 8, 0);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, 126);

    auto *dismiss = watch_ui::create_solid_pill(overlay, "暂时忽略", 0x30445D, 0xFFFFFF, 135, 52);
    lv_obj_align(dismiss, LV_ALIGN_TOP_MID, 0, 227);
    lv_obj_add_event_cb(dismiss, [](lv_event_t *event) {
        auto *self = static_cast<Display *>(lv_event_get_user_data(event));
        auto *button = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
        lv_obj_delete_async(lv_obj_get_parent(button));
        self->factory_warning_pending_.store(false);
        self->force_lvgl_overlay(false);
        WifiProvisioning::get_instance().show_first_setup_if_needed();
    }, LV_EVENT_CLICKED, this);
}

bool Display::start_display_service()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(DisplayHelper::is_available(), false, "Display service is not available");

    display_service_binding_ = service::ServiceManager::get_instance().bind(DisplayHelper::get_name().data());
    BROOKESIA_CHECK_FALSE_RETURN(display_service_binding_.is_valid(), false, "Failed to bind Display service");

    auto outputs_json = DisplayHelper::call_function_sync<boost::json::array>(
                            DisplayHelper::FunctionId::GetOutputs,
                            service::helper::Timeout(DISPLAY_SERVICE_TIMEOUT_MS)
                        );
    BROOKESIA_CHECK_FALSE_RETURN(
        outputs_json.has_value(), false, "Failed to get Display outputs: %1%", outputs_json.error()
    );

    std::vector<DisplayHelper::OutputInfo> outputs;
    BROOKESIA_CHECK_FALSE_RETURN(
        BROOKESIA_DESCRIBE_FROM_JSON(boost::json::value(outputs_json.value()), outputs), false,
        "Failed to parse Display outputs"
    );
    BROOKESIA_CHECK_FALSE_RETURN(!outputs.empty(), false, "No Display output is available");

    const auto &main_output = outputs.front();
    BROOKESIA_CHECK_FALSE_RETURN(
        (main_output.width > 0) && (main_output.height > 0), false,
        "Invalid Display output size: %1%x%2%", main_output.width, main_output.height
    );

    display_output_name_ = main_output.name;
    display_output_id_ = main_output.id;
    display_width_ = main_output.width;
    display_height_ = main_output.height;
    BROOKESIA_LOGI("Using display output %1% (%2%x%3%)", display_output_name_, display_width_, display_height_);

    return true;
}

bool Display::start_lvgl_display_source()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    gui::lvgl::DisplaySourceConfig config{};
    config.output_name = "";
    config.task_core_id = CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_INIT_THREAD_CORE_ID;
    config.task_priority = 10;
    config.tick_period_ms = 1;
    config.task_min_delay_ms = 1;
    config.task_max_delay_ms = 5;
    config.task_stack_size = 8192;
    // Keep the LVGL task stack and the two small QSPI DMA strips in SRAM.
    // At 360 x 12 x RGB565 this costs 17,280 bytes for both buffers. Full
    // screen transitions no longer require SPI to read strips from PSRAM.
    config.stack_in_psram = false;
    config.require_double_buffer = true;
    config.use_psram = false;
    config.buffer_height = 12;
    config.on_spi_flush = [](bool completed) {
        auto &self = Display::get_instance();
        const auto touch_us = self.pending_touch_frame_us_.exchange(0, std::memory_order_relaxed);
        if (touch_us != 0) {
            const auto elapsed = esp_timer_get_time() - touch_us;
            ESP_LOGI("UI_PERF", "gesture_to_first_spi_%s_us=%lld", completed ? "complete" : "submit",
                     static_cast<long long>(elapsed));
        }
    };

    auto &source = LvglDisplaySource::get_instance();
    BROOKESIA_CHECK_FALSE_RETURN(source.start(config), false, "Failed to start LVGL display source");

    install_indev_input_guard();
    install_perf_probe();
    return true;
}

void Display::install_perf_probe()
{
    struct PerfState {
        int64_t refr_start_us = 0;
        int64_t flush_start_us = 0;
        int64_t wait_start_us = 0;
        int64_t win_start_us = 0;
        uint32_t frames = 0;
        uint32_t strips = 0;
        uint64_t total_frame_us = 0;
        uint64_t total_flush_us = 0;
        uint64_t total_wait_us = 0;
        uint32_t frame_flush_us = 0;
        uint32_t frame_wait_us = 0;
        uint32_t max_frame_us = 0;
        uint32_t pixels = 0;
        uint32_t total_pixels = 0;
        uint16_t frame_strips = 0;
        int64_t previous_frame_us = 0;
        std::array<uint32_t, 128> intervals{};
        size_t interval_count = 0;
        uint32_t long_intervals = 0;
        uint32_t over_50ms = 0;
        lv_timer_t *idle_timer = nullptr;
    };
    static PerfState s_perf;

    static const auto report = [](PerfState &p, int64_t end_us) {
        const auto elapsed_us = std::max<int64_t>(1, end_us - p.win_start_us);
        if (p.interval_count > 0 && p.frames > 0) {
            const double frames = static_cast<double>(p.frames);
            const double avg_ms = p.total_frame_us / (frames * 1000.0);
            const double flush_ms = p.total_flush_us / (frames * 1000.0);
            const double wait_ms = p.total_wait_us / (frames * 1000.0);
            std::sort(p.intervals.begin(), p.intervals.begin() + p.interval_count);
            const auto percentile_ms = [&p](size_t percent) {
                const size_t rank = (p.interval_count * percent + 99) / 100;
                return p.intervals[rank - 1] / 1000.0;
            };
            ESP_LOGI("UI_PERF", "lvgl_fps=%.1f frames=%lu window=%.0fms avg=%.2fms (draw=%.2f flush_cb=%.2f wait=%.2f strips/f=%.1f pixels/f=%.0f) max=%.2fms lvgl_gap p50/p95/p99=%.2f/%.2f/%.2fms >33ms=%lu >50ms=%lu",
                     frames * 1000000.0 / elapsed_us, static_cast<unsigned long>(p.frames), elapsed_us / 1000.0, avg_ms,
                     std::max(0.0, avg_ms - flush_ms - wait_ms), flush_ms, wait_ms, p.strips / frames, p.total_pixels / frames,
                     p.max_frame_us / 1000.0, percentile_ms(50), percentile_ms(95), percentile_ms(99),
                     static_cast<unsigned long>(p.long_intervals), static_cast<unsigned long>(p.over_50ms));
        }
        p.win_start_us = end_us;
        p.frames = p.strips = p.total_pixels = p.max_frame_us = 0;
        p.total_frame_us = p.total_flush_us = p.total_wait_us = 0;
        p.interval_count = p.long_intervals = p.over_50ms = 0;
    };

    esp_lv_adapter_lock(-1);
    lib_utils::FunctionGuard unlock_guard([]() {
        esp_lv_adapter_unlock();
    });

    lv_display_t *disp = LvglDisplaySource::get_instance().display();
    if (disp == nullptr) {
        disp = lv_display_get_default();
    }
    if (disp == nullptr) {
        return;
    }
    if (lv_timer_t *refr_t = lv_display_get_refr_timer(disp); refr_t != nullptr) {
        lv_timer_set_period(refr_t, 8);
    }
    if (lv_timer_t *anim_t = lv_anim_get_timer(); anim_t != nullptr) {
        lv_timer_set_period(anim_t, 8);
    }
    s_perf.win_start_us = esp_timer_get_time();
    s_perf.idle_timer = lv_timer_create([](lv_timer_t *timer) {
        auto &p = *static_cast<PerfState *>(lv_timer_get_user_data(timer));
        if (esp_timer_get_time() - p.previous_frame_us >= 200000) {
            if (p.previous_frame_us != 0) report(p, p.previous_frame_us);
            p.previous_frame_us = 0;
            lv_timer_pause(timer);
        }
    }, 100, &s_perf);
    if (s_perf.idle_timer) lv_timer_pause(s_perf.idle_timer);

    lv_display_add_event_cb(disp, [](lv_event_t *e) {
        auto *p = static_cast<PerfState *>(lv_event_get_user_data(e));
        p->refr_start_us = esp_timer_get_time();
        p->frame_strips = 0;
        p->pixels = 0;
        p->frame_flush_us = 0;
        p->frame_wait_us = 0;
    }, LV_EVENT_REFR_START, &s_perf);

    lv_display_add_event_cb(disp, [](lv_event_t *e) {
        auto *p = static_cast<PerfState *>(lv_event_get_user_data(e));
        p->flush_start_us = esp_timer_get_time();
        p->frame_strips++;
        if (const auto *area = static_cast<const lv_area_t *>(lv_event_get_param(e))) {
            p->pixels += static_cast<uint32_t>(lv_area_get_size(area));
            auto &self = Display::get_instance();
            if (self.screen_launcher_ && !watch_intercom::foreground_call() && !watch_intercom::monitor_page_visible()) {
                self.screen_launcher_->cache_app_frame(static_cast<lv_display_t *>(lv_event_get_target(e)), *area);
            }
        }
    }, LV_EVENT_FLUSH_START, &s_perf);

    lv_display_add_event_cb(disp, [](lv_event_t *e) {
        auto *p = static_cast<PerfState *>(lv_event_get_user_data(e));
        const int64_t now = esp_timer_get_time();
        if (p->flush_start_us > 0 && now >= p->flush_start_us) {
            p->frame_flush_us += static_cast<uint32_t>(now - p->flush_start_us);
        }
    }, LV_EVENT_FLUSH_FINISH, &s_perf);

    lv_display_add_event_cb(disp, [](lv_event_t *e) {
        auto *p = static_cast<PerfState *>(lv_event_get_user_data(e));
        p->wait_start_us = esp_timer_get_time();
    }, LV_EVENT_FLUSH_WAIT_START, &s_perf);

    lv_display_add_event_cb(disp, [](lv_event_t *e) {
        auto *p = static_cast<PerfState *>(lv_event_get_user_data(e));
        const int64_t now = esp_timer_get_time();
        if (p->wait_start_us > 0 && now >= p->wait_start_us) {
            p->frame_wait_us += static_cast<uint32_t>(now - p->wait_start_us);
        }
    }, LV_EVENT_FLUSH_WAIT_FINISH, &s_perf);

    lv_display_add_event_cb(disp, [](lv_event_t *e) {
        auto *p = static_cast<PerfState *>(lv_event_get_user_data(e));
        const int64_t now = esp_timer_get_time();
        if (p->frame_strips == 0) {
            return;
        }
        // A gap between redraw bursts is not part of the continuous-frame distribution.
        if (p->previous_frame_us == 0 || now - p->previous_frame_us > 200000) {
            if (p->previous_frame_us != 0) report(*p, p->previous_frame_us);
            p->win_start_us = p->refr_start_us;
            if (p->idle_timer) lv_timer_resume(p->idle_timer);
        } else {
            const auto interval = static_cast<uint32_t>(now - p->previous_frame_us);
            if (p->interval_count < p->intervals.size()) {
                p->intervals[p->interval_count++] = interval;
            }
            p->long_intervals += interval > 33333;
            p->over_50ms += interval > 50000;
        }
        p->previous_frame_us = now;
        p->strips += p->frame_strips;
        p->total_pixels += p->pixels;
        p->total_flush_us += p->frame_flush_us;
        p->total_wait_us += p->frame_wait_us;
        const uint32_t frame_us = (p->refr_start_us > 0 && now >= p->refr_start_us)
                                  ? static_cast<uint32_t>(now - p->refr_start_us)
                                  : 0;
        p->frames++;
        p->total_frame_us += frame_us;
        if (frame_us > p->max_frame_us) {
            p->max_frame_us = frame_us;
        }
        if (now - p->win_start_us >= 1000000) report(*p, now);
        Display::get_instance().record_transition_frame(now);
    }, LV_EVENT_REFR_READY, &s_perf);
}

void Display::begin_transition_sample(bool launcher, bool exiting)
{
    auto &sample = transition_sample_;
    sample = {};
    sample.start_us = esp_timer_get_time();
    sample.launcher = launcher;
    sample.exiting = exiting;
}

void Display::record_transition_frame(int64_t now_us)
{
    auto &sample = transition_sample_;
    if (sample.start_us == 0) return;
    if (sample.last_frame_us != 0) {
        const auto gap = static_cast<uint32_t>(now_us - sample.last_frame_us);
        if (sample.gap_count < sample.gaps_us.size()) {
            sample.gaps_us[sample.gap_count++] = gap;
        }
        sample.gaps_over_50ms += gap > 50000;
    }
    sample.last_frame_us = now_us;
    ++sample.frames;
}

void Display::cancel_transition_sample(bool launcher)
{
    if (transition_sample_.launcher == launcher) transition_sample_.start_us = 0;
}

void Display::end_transition_sample(bool launcher, bool exiting)
{
    auto &sample = transition_sample_;
    if (sample.start_us == 0 || sample.launcher != launcher || sample.exiting != exiting) return;
    const double total_ms = (esp_timer_get_time() - sample.start_us) / 1000.0;
    std::sort(sample.gaps_us.begin(), sample.gaps_us.begin() + sample.gap_count);
    const double p95_ms = sample.gap_count ? sample.gaps_us[(sample.gap_count * 95 + 99) / 100 - 1] / 1000.0 : 0;
    uint64_t measured_us = 0;
    for (size_t i = 0; i < sample.gap_count; ++i) measured_us += sample.gaps_us[i];
    const double fps = measured_us ? sample.gap_count * 1000000.0 / measured_us : 0;
    ESP_LOGI("UI_PERF", "transition=%s.%s frames=%u duration_ms=%.2f lvgl_fps=%.1f gap_p95_ms=%.2f over_50ms=%u",
             launcher ? "launcher" : "control_center", exiting ? "out" : "in", sample.frames,
             total_ms, fps, p95_ms, sample.gaps_over_50ms);
    sample.start_us = 0;
}

void Display::install_indev_input_guard()
{
    esp_lv_adapter_lock(-1);
    lib_utils::FunctionGuard unlock_guard([]() {
        esp_lv_adapter_unlock();
    });

    lv_indev_t *indev = lv_indev_get_next(nullptr);
    while (indev != nullptr) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            lv_indev_read_cb_t cur_cb = lv_indev_get_read_cb(indev);
            if ((cur_cb != nullptr) && (cur_cb != wrapped_indev_read_cb)) {
                pointer_indev_ = indev;
                orig_indev_read_cb_ = cur_cb;
                lv_indev_set_read_cb(indev, wrapped_indev_read_cb);
                lv_indev_add_event_cb(indev, [](lv_event_t *event) {
                    if (Display::get_instance().is_click_allowed()) {
                        watch_ui::animate_tap(static_cast<lv_obj_t *>(lv_event_get_param(event)));
                    }
                }, LV_EVENT_SHORT_CLICKED, nullptr);
                /* Responsive scroll threshold + smooth watch inertia + 125Hz touch sampling. */
                lv_indev_set_scroll_limit(indev, 8);
                lv_indev_set_scroll_throw(indev, 10);
                if (lv_timer_t *rt = lv_indev_get_read_timer(indev); rt != nullptr) {
                    lv_timer_set_period(rt, 8);
                }
                BROOKESIA_LOGI("Installed responsive input guard (125Hz indev, scroll_limit=6, throw=10)");
            }
            break;
        }
        indev = lv_indev_get_next(indev);
    }
}

void Display::lock_input_for_ms(uint32_t duration_ms)
{
    const int64_t until_us = esp_timer_get_time() + static_cast<int64_t>(duration_ms) * 1000;
    input_block_until_us_.store(until_us, std::memory_order_release);
}

bool Display::is_input_locked() const
{
    return esp_timer_get_time() < input_block_until_us_.load(std::memory_order_acquire);
}

void Display::notify_scroll_activity()
{
    last_scroll_us_.store(esp_timer_get_time(), std::memory_order_release);
}

bool Display::is_interaction_busy() const
{
    if (pointer_pressed_ || is_follow_drag() || follow_settling_ || is_input_locked()) {
        return true;
    }
    return (esp_timer_get_time() - last_scroll_us_.load(std::memory_order_acquire)) < 240000;
}

void Display::heal_stale_follow_settling()
{
    if (!follow_settling_) {
        follow_settling_since_us_ = 0;
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (follow_settling_since_us_ == 0) {
        follow_settling_since_us_ = now;
        return;
    }
    /* Watchdog self-heal: a settle animation is <=175ms; never allow gesture deadlock >450ms */
    if ((now - follow_settling_since_us_) > 450000) {
        ESP_LOGW("Display", "Auto-healing stale follow_settling_ state after %lld ms",
                 static_cast<long long>((now - follow_settling_since_us_) / 1000));
        follow_settling_ = false;
        follow_settling_since_us_ = 0;
        follow_active_.store(false, std::memory_order_release);
        follow_mode_.store(0, std::memory_order_relaxed);
    }
}

bool Display::is_click_allowed() const
{
    if (is_input_locked() || is_follow_drag() || follow_settling_ || press_braked_scroll_) {
        return false;
    }
    /* Post-scroll cooldown (140 ms): prevents phantom tap on finger lift right after scrolling. */
    if ((esp_timer_get_time() - last_scroll_us_.load(std::memory_order_acquire)) < 140000) {
        return false;
    }
    const auto *active = lv_indev_active();
    return active == nullptr || active != pointer_indev_ ||
           (!pointer_moved_ && lv_indev_get_scroll_obj(pointer_indev_) == nullptr);
}

void Display::wrapped_indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    auto &self = Display::get_instance();
    self.heal_stale_follow_settling();
    if (self.orig_indev_read_cb_ != nullptr) {
        self.orig_indev_read_cb_(indev, data);
    }

    const bool pressed = data->state == LV_INDEV_STATE_PRESSED;
    if (self.is_input_locked() || self.is_follow_drag() || self.follow_settling_ || self.wait_indev_release_) {
        self.wait_indev_release_ = pressed;
        self.pointer_pressed_ = false;
        self.press_braked_scroll_ = false;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    if (pressed && !self.pointer_pressed_) {
        self.pointer_press_point_ = data->point;
        self.pointer_last_point_ = data->point;
        self.pointer_travel_px_ = 0;
        /* iOS/WearOS momentum-brake rule: touching a scrolling/coasting list only stops
         * inertia and MUST NOT fire a click on the card under the finger. */
        const bool coasting = (esp_timer_get_time() - self.last_scroll_us_.load(std::memory_order_acquire)) < 220000;
        self.press_braked_scroll_ = coasting || (lv_indev_get_scroll_obj(indev) != nullptr);
        self.pointer_moved_ = self.press_braked_scroll_;
    } else if (pressed) {
        const int dx = data->point.x - self.pointer_press_point_.x;
        const int dy = data->point.y - self.pointer_press_point_.y;
        self.pointer_travel_px_ += std::abs(data->point.x - self.pointer_last_point_.x) +
                                   std::abs(data->point.y - self.pointer_last_point_.y);
        self.pointer_last_point_ = data->point;
        self.pointer_moved_ |= exceeded_tap_slop(dx, dy) ||
                               (self.pointer_travel_px_ >= 14) ||
                               (lv_indev_get_scroll_obj(indev) != nullptr);
    }
    self.pointer_pressed_ = pressed;
}

void Display::cancel_pointer_press()
{
    if (pointer_indev_ != nullptr) {
        wait_indev_release_ = pointer_pressed_;
        pointer_moved_ = true;
        lv_indev_reset(pointer_indev_, nullptr);
    }
}

bool Display::set_active_source_role(DrawSource source, std::function<void()> on_ready)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    if (watch_intercom::overlay_visible() || factory_warning_pending_.load() ||
        (!expression_assets_ready_ && source == DrawSource::Emote)) source = DrawSource::Lvgl;

    /* While the LVGL boot animation is playing, defer switching away to Emote/Video */
    if (boot_splash_active_.load(std::memory_order_acquire) && source != DrawSource::Lvgl) {
        deferred_post_boot_source_.store(static_cast<uint8_t>(source), std::memory_order_release);
        return true;
    }

    std::string source_role;
    switch (source) {
    case DrawSource::Lvgl:
        source_role = gui::lvgl::DISPLAY_SOURCE_ROLE;
        break;
    case DrawSource::Emote:
        source_role = expression::Emote::DISPLAY_SOURCE_ROLE;
        break;
    case DrawSource::Video:
        source_role = std::string(VideoHelper::DISPLAY_SOURCE_ROLE);
        break;
    default:
        return false;
    }

    BROOKESIA_CHECK_FALSE_RETURN(!source_role.empty(), false, "Display source role is not initialized");

    const auto request = source_request_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto result_handler = [this, source, request, on_ready = std::move(on_ready)](service::FunctionResult && result) {
        if (!result.success) {
            BROOKESIA_LOGE("Failed to set active display source role: %1%", result.error_message);
        }
        if (on_ready) {
            send_display_task([this, request, on_ready, success = result.success]() {
                if (request != source_request_.load(std::memory_order_relaxed)) {
                    return;
                }
                if (success) {
                    on_ready();
                } else {
                    pending_touch_frame_us_ = 0;
                }
            });
        }
    };
    auto dispatched = DisplayHelper::call_function_async(
                          DisplayHelper::FunctionId::SetActiveSourceRole,
                          std::string(),
                          source_role,
                          result_handler
                      );
    BROOKESIA_CHECK_FALSE_RETURN(dispatched, false, "Failed to dispatch active display source role switch");

    return true;
}

bool Display::show_video()
{
    return set_active_source_role(DrawSource::Video);
}

bool Display::show_emote()
{
    return set_active_source_role(DrawSource::Emote);
}

bool Display::start_expression_emote_assets()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!EmoteHelper::is_available()) {
        BROOKESIA_LOGW("Emote is not available, skip initialization");
        return true;
    }

    BROOKESIA_LOGI("Initializing emote assets...");

    emote_service_binding_ = service::ServiceManager::get_instance().bind(EmoteHelper::get_name().data());
    BROOKESIA_CHECK_FALSE_RETURN(emote_service_binding_.is_valid(), false, "Failed to bind Emote service");

    {
        EmoteHelper::Config config{
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT && CONFIG_SPIRAM
            .buf_pixels = static_cast<size_t>(display_width_ * 90),
            .fps = 30,
#endif
            .task_priority = 8,
            .task_stack = 6 * 1024,
            .task_affinity = CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_INIT_THREAD_CORE_ID,
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT && CONFIG_SPIRAM
            // The renderer uses RAM assets. Preserve internal heap for Bluetooth and audio.
            .task_stack_in_ext = true,
#endif
            .flag_buff_dma = true,
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT && CONFIG_SPIRAM
            .flag_buff_spiram = true,
#endif
        };
        auto result = EmoteHelper::call_function_sync(
                          EmoteHelper::FunctionId::SetConfig, BROOKESIA_DESCRIBE_TO_JSON(config).as_object()
                      );
        BROOKESIA_CHECK_FALSE_RETURN(result.has_value(), false, "Failed to set emote config: %1%", result.error());
    }

    {
        EmoteHelper::AssetSource source{
            .source = ASSETS_PARTITION_NAME,
            .type = EmoteHelper::AssetSourceType::PartitionLabel,
            .flag_enable_mmap = false,
        };
        auto result = EmoteHelper::call_function_sync(
                          EmoteHelper::FunctionId::LoadAssetsSource, BROOKESIA_DESCRIBE_TO_JSON(source).as_object(),
                          service::helper::Timeout(LOAD_ASSETS_TIMEOUT_MS)
                      );
        BROOKESIA_CHECK_FALSE_RETURN(result.has_value(), false, "Failed to load emote assets: %1%", result.error());
    }

    {
        auto result = EmoteHelper::call_function_sync(
                          EmoteHelper::FunctionId::SetEventMessage,
                          BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Idle)
                      );
        BROOKESIA_CHECK_FALSE_RETURN(
            result.has_value(), false, "Failed to set emote event message: %1%", result.error()
        );
    }
    /* Render the default neutral eyes immediately at boot, before Wi-Fi/Agent connect. */
    (void)EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "neutral");
#if VOCAT_CANVAS_ANIMATIONS
    if (!expression::Emote::get_instance().set_music_clip({vocat_music_start, vocat_music_end})) {
        ESP_LOGW("Display", "VoCat music animation unavailable");
    }
#endif

    return true;
}

extern bool ai_agents_is_any_music_playing();
extern bool ai_agents_xiaozhi_binding_banner_visible();

bool Display::start_gesture()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(!display_output_name_.empty(), false, "Display output is not initialized");

    auto config = gesture_data_;
    config.enabled = true;
    config.detect_period_ms = 8;
    config.release_debounce_ms = 14;
    config.threshold.direction_horizon = 22;
    config.threshold.direction_vertical = 22;
    config.threshold.horizontal_edge = 40;
    config.threshold.vertical_edge = 40;
    config.threshold.duration_short_ms = 260;
    config.threshold.speed_slow_px_per_ms = 0.35F;
    auto config_json = BROOKESIA_DESCRIBE_TO_JSON(config).as_object();
    auto result = DisplayHelper::call_function_sync(
                      DisplayHelper::FunctionId::SetTouchGestureConfig,
                      static_cast<double>(display_output_id_),
                      config_json,
                      service::helper::Timeout(DISPLAY_SERVICE_TIMEOUT_MS)
                  );
    BROOKESIA_CHECK_FALSE_RETURN(
        result.has_value(), false, "Failed to configure Display touch gesture: %1%", result.error()
    );

    gesture_event_connection_ = esp_brookesia::service::Display::get_instance().connect_touch_gesture(
        display_output_name_, [this](const std::string &, const GestureInfo &info) { queue_gesture(info); });
    BROOKESIA_CHECK_FALSE_RETURN(
        gesture_event_connection_.connected(), false, "Failed to subscribe Display touch gesture event"
    );

    BROOKESIA_LOGI("Display touch gesture enabled for output %1%", display_output_name_);
    return true;
}

void Display::queue_gesture(const GestureInfo &info)
{
    GestureSample sample{info, esp_timer_get_time()};
    if (info.event_type != GestureEventType::Pressing) {
        {
            std::lock_guard lock(gesture_queue_mutex_);
            pending_gesture_move_.reset();
        }
        send_display_task([this, sample = std::move(sample)] {
            gesture_sample_us_ = sample.received_us;
            handle_gesture(sample.info);
        });
        return;
    }

    std::shared_ptr<GestureSample> queued;
    {
        std::lock_guard lock(gesture_queue_mutex_);
        if (pending_gesture_move_) {
            *pending_gesture_move_ = std::move(sample);
            return;
        }
        queued = std::make_shared<GestureSample>(std::move(sample));
        pending_gesture_move_ = queued;
    }
    if (!send_display_task([this, queued] {
        GestureSample latest;
        {
            std::lock_guard lock(gesture_queue_mutex_);
            latest = std::move(*queued);
            if (pending_gesture_move_ == queued) pending_gesture_move_.reset();
        }
        gesture_sample_us_ = latest.received_us;
        handle_gesture(latest.info);
    })) {
        std::lock_guard lock(gesture_queue_mutex_);
        if (pending_gesture_move_ == queued) pending_gesture_move_.reset();
    }
}

void Display::handle_gesture(const GestureInfo &info)
{
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    extern void vocat_shell_screen_activity();
    vocat_shell_screen_activity();
#endif
    heal_stale_follow_settling();
    const bool setup = WifiProvisioning::get_instance().setup_open();
    const bool intercom = watch_intercom::foreground_call() || watch_intercom::monitor_page_visible();
    const bool pairing = screen_settings_ && screen_settings_->lan_pairing_open();
    // An overlay can take the release from an in-flight drag. Finish that drag
    // before handing input to the overlay, otherwise LVGL stays locked out.
    if (is_follow_drag() && !follow_settling_ &&
        (setup || intercom || pairing || info.event_type == GestureEventType::Press)) {
        gesture_consumed_ = true;
        handle_follow_release(info, true);
        return;
    }
    if (setup) {
        const int dx = info.stop_x - info.start_x;
        const int dy = info.stop_y - info.start_y;
        if (info.event_type == GestureEventType::Release && dx >= 54 && dx > std::abs(dy)) {
            send_display_task([]() { WifiProvisioning::get_instance().close_setup_page(); });
        }
        gesture_consumed_ = true;
        return;
    }
    if (intercom) {
        gesture_consumed_ = true;
        return;
    }
    if (!ui_state_machine_ || booting()) {
        return;
    }
    if (pairing) {
        gesture_consumed_ = true;
        if (info.event_type == GestureEventType::Release && info.stop_x - info.start_x >= 54 &&
            info.stop_x - info.start_x > std::abs(info.stop_y - info.start_y)) {
            send_display_task([this] { screen_settings_->close_lan_pairing(); });
        }
        return;
    }
    if (info.event_type == GestureEventType::Press) {
        gesture_moved_ = false;
        const bool locked = is_input_locked();
        const bool player_already_open = locked && screen_netease_ && !screen_netease_->is_subview_open() &&
            current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease);
        // Accept a swipe that starts on the visible player and reaches the threshold after unlock.
        gesture_consumed_ = (locked && !player_already_open) || is_follow_drag() || follow_settling_;
        return;
    }

    const int dx = info.stop_x - info.start_x;
    const int dy = info.stop_y - info.start_y;
    gesture_moved_ |= exceeded_tap_slop(dx, dy);

    if (info.event_type == GestureEventType::Release) {
        if (is_follow_drag() && !follow_settling_) {
            handle_follow_release(info);
        } else if (!gesture_consumed_ && !is_input_locked() && dx >= 54 &&
                   dx * 10 > std::abs(dy) * 13) {
            const auto current = ui_state_machine_->get_current_state();
            bool removed = false;
            if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications)) {
                removed = screen_notifications_->close_notice_detail() ||
                          screen_notifications_->dismiss_notice_at(info.start_x, info.start_y);
            } else if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::ControlCenter)) {
                removed = screen_control_center_->dismiss_status_at(info.start_x, info.start_y);
            } else if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease)) {
                const lv_point_t start{info.start_x, info.start_y};
                if (!screen_netease_->owns_drag_at(start) &&
                    (!pointer_indev_ || !lv_indev_get_scroll_obj(pointer_indev_))) {
                    cancel_pointer_press();
                    if (!screen_netease_->is_subview_open()) pending_touch_frame_us_ = gesture_sample_us_;
                    if (!trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollRight))) {
                        pending_touch_frame_us_ = 0;
                    }
                }
            }
            if (removed) cancel_pointer_press();
        } else if (!gesture_consumed_ && !gesture_moved_ && !is_input_locked() && !follow_settling_ &&
                   info.flags_short_duration) {
            const auto current = ui_state_machine_->get_current_state();
            if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications) &&
                is_click_allowed() && screen_notifications_->can_tap_to_close(info.start_x, info.start_y)) {
                std::string active, error;
                open_app("emote", active, error, false);
            } else if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
                // The 360 px Emote artwork puts the status label at x=100..259, y=40..79.
                if (ai_agents_xiaozhi_binding_banner_visible() &&
                    info.start_x >= 100 && info.start_x < 260 && info.start_y >= 36 && info.start_y < 84) {
                    open_binding_or_update(true);
                } else if (ai_agents_is_any_music_playing()) {
                    const auto music = media::MusicSession::get_instance().snapshot(false);
                    const bool netease = music.source == media::MusicSource::Netease ||
                        (music.source == media::MusicSource::None &&
                         watch_config::get().default_music_app == watch_config::MusicApp::Netease);
                    reveal_emote_music(netease ? DisplayAction::OpenNetease : DisplayAction::OpenMusic);
                } else {
                    const auto ts = timer_snapshot();
                    if ((ts.is_countdown || ts.is_pomodoro) && ts.running && ts.remaining_ms > 0) {
                        trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenTimer));
                    }
                }
            }
        }
        gesture_consumed_ = true;
        return;
    }
    if ((gesture_consumed_ && !is_follow_drag()) || follow_settling_ || is_input_locked()) {
        return;
    }
    if (handle_follow_pressing(info)) {
        return;
    }
    if (info.direction == GestureDirection::None || !gesture_moved_) {
        return;
    }
    const auto action = get_ui_action_from_gesture(info);
    if (action != DisplayAction::Max) {
        const bool netease_exit = info.direction == GestureDirection::Right &&
                                  current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease) &&
                                  !screen_netease_->is_subview_open();
        cancel_pointer_press();
        lock_input_for_ms(140);
        gesture_consumed_ = true;
        if (netease_exit) pending_touch_frame_us_ = gesture_sample_us_;
        if (!trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(action)) && netease_exit) {
            pending_touch_frame_us_ = 0;
        }
    }
}

void Display::stop_gesture()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    gesture_event_connection_.disconnect();
    gesture_consumed_ = true;
}

void Display::open_wifi_editor(const std::string &ssid)
{
    pending_wifi_info_ = PendingWifiInfo{};
    pending_wifi_ssid_ = ssid;
    trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWifi));
}

void Display::open_wifi_info(const std::string &ssid)
{
    PendingWifiInfo info{};
    info.ssid = ssid;
    info.is_connected = true;
    info.is_saved = true;
    open_wifi_info(info);
}

void Display::open_wifi_info(const PendingWifiInfo &info)
{
    pending_wifi_ssid_.clear();
    pending_wifi_info_ = info;
    trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWifi));
}

std::string Display::take_pending_info_ssid()
{
    std::string ssid = pending_wifi_info_.ssid;
    pending_wifi_info_ = PendingWifiInfo{};
    return ssid;
}

Display::PendingWifiInfo Display::take_pending_wifi_info()
{
    PendingWifiInfo info = std::move(pending_wifi_info_);
    pending_wifi_info_ = PendingWifiInfo{};
    return info;
}

std::string Display::take_pending_ssid()
{
    std::string ssid = pending_wifi_ssid_;
    pending_wifi_ssid_.clear();
    return ssid;
}

void Display::open_bluetooth_settings_direct()
{
    if (screen_settings_ != nullptr) {
        screen_settings_->request_direct_bluetooth_page();
    }
    trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenSettings));
}

void Display::open_cloud_bind_direct()
{
    if (screen_settings_ != nullptr) {
        screen_settings_->request_direct_cloud_page();
    }
    trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenSettings));
}

void Display::open_monitor_settings()
{
    if (!screen_settings_) return;
    screen_settings_->request_direct_monitor_page();
    trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenSettings));
}

bool Display::start_ui_state_machine()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_EXCEPTION_RETURN(
        ui_state_machine_ = std::make_unique<lib_utils::StateMachine>(), false, "Failed to create state machine"
    );

    std::shared_ptr<ScreenSettings> screen_settings;
    std::shared_ptr<ScreenControlCenter> screen_control_center;
    std::shared_ptr<ScreenNotifications> screen_notifications;
    std::shared_ptr<ScreenMinusOne> screen_minus_one;
    std::shared_ptr<ScreenAlarm> screen_alarm;
    std::shared_ptr<ScreenWeather> screen_weather;
    std::shared_ptr<ScreenEmote> screen_emote;
    std::shared_ptr<ScreenLauncher> screen_launcher;
    std::shared_ptr<ScreenCamera> screen_camera;
    std::shared_ptr<ScreenAlbum> screen_album;
    std::shared_ptr<ScreenWifi> screen_wifi;
    std::shared_ptr<ScreenWifiList> screen_wifi_list;
    std::shared_ptr<ScreenMusic> screen_music;
    std::shared_ptr<ScreenFiles> screen_files;
    std::shared_ptr<ScreenTimer> screen_timer;
    std::shared_ptr<ScreenGame> screen_game;
    std::shared_ptr<ScreenMemo> screen_memo;
    std::shared_ptr<ScreenWoodfish> screen_woodfish;
    std::shared_ptr<ScreenNetease> screen_netease;
    std::shared_ptr<ScreenAbout> screen_about;
    {
        esp_lv_adapter_lock(-1);
        lib_utils::FunctionGuard unlock_guard([this]() {
            esp_lv_adapter_unlock();
        });
        if (lv_obj_t *active_screen = lv_screen_active(); active_screen != nullptr) {
            const lv_style_selector_t main_default =
                static_cast<lv_style_selector_t>(LV_PART_MAIN) | static_cast<lv_style_selector_t>(LV_STATE_DEFAULT);
            lv_obj_set_style_bg_color(active_screen, lv_color_black(), main_default);
            lv_obj_set_style_bg_opa(active_screen, LV_OPA_COVER, main_default);
        }
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_settings = std::make_shared<ScreenSettings>(), false, "Failed to create state"
        );
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_emote = std::make_shared<ScreenEmote>(), false, "Failed to create state"
        );
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_launcher = std::make_shared<ScreenLauncher>(), false, "Failed to create state"
        );
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_camera = std::make_shared<ScreenCamera>(), false, "Failed to create state"
        );
        screen_camera_ = screen_camera;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_album = std::make_shared<ScreenAlbum>(), false, "Failed to create state"
        );
        screen_album_ = screen_album;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_wifi = std::make_shared<ScreenWifi>(), false, "Failed to create state"
        );
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_wifi_list = std::make_shared<ScreenWifiList>(), false, "Failed to create state"
        );
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_control_center = std::make_shared<ScreenControlCenter>(), false, "Failed to create state"
        );
        screen_control_center_ = screen_control_center;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_notifications = std::make_shared<ScreenNotifications>(), false, "Failed to create state"
        );
        screen_notifications_ = screen_notifications;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_minus_one = std::make_shared<ScreenMinusOne>(), false, "Failed to create state"
        );
        screen_minus_one_ = screen_minus_one;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_alarm = std::make_shared<ScreenAlarm>(), false, "Failed to create state"
        );
        screen_alarm_ = screen_alarm;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_weather = std::make_shared<ScreenWeather>(), false, "Failed to create state"
        );
        screen_weather_ = screen_weather;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_music = std::make_shared<ScreenMusic>(), false, "Failed to create state"
        );
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_files = std::make_shared<ScreenFiles>(), false, "Failed to create state"
        );
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_timer = std::make_shared<ScreenTimer>(), false, "Failed to create state"
        );
        screen_timer_ = screen_timer;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_game = std::make_shared<ScreenGame>(), false, "Failed to create state"
        );
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_memo = std::make_shared<ScreenMemo>(), false, "Failed to create state"
        );
        screen_memo_ = screen_memo;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_woodfish = std::make_shared<ScreenWoodfish>(), false, "Failed to create state"
        );
        screen_woodfish_ = screen_woodfish;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_netease = std::make_shared<ScreenNetease>(), false, "Failed to create state"
        );
        screen_netease_ = screen_netease;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_about = std::make_shared<ScreenAbout>(), false, "Failed to create state"
        );
    }

    auto add_settings_ret = ui_state_machine_->add_state(screen_settings);
    BROOKESIA_CHECK_FALSE_RETURN(add_settings_ret, false, "Failed to add state");
    auto add_cc_ret = ui_state_machine_->add_state(screen_control_center);
    BROOKESIA_CHECK_FALSE_RETURN(add_cc_ret, false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_notifications), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_minus_one), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_alarm), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_weather), false, "Failed to add state");
    auto add_emote_ret = ui_state_machine_->add_state(screen_emote);
    BROOKESIA_CHECK_FALSE_RETURN(add_emote_ret, false, "Failed to add state");
    auto add_launcher_ret = ui_state_machine_->add_state(screen_launcher);
    BROOKESIA_CHECK_FALSE_RETURN(add_launcher_ret, false, "Failed to add state");
    auto add_camera_ret = ui_state_machine_->add_state(screen_camera);
    BROOKESIA_CHECK_FALSE_RETURN(add_camera_ret, false, "Failed to add state");
    auto add_album_ret = ui_state_machine_->add_state(screen_album);
    BROOKESIA_CHECK_FALSE_RETURN(add_album_ret, false, "Failed to add state");
    auto add_wifi_list_ret = ui_state_machine_->add_state(screen_wifi_list);
    BROOKESIA_CHECK_FALSE_RETURN(add_wifi_list_ret, false, "Failed to add state");
    auto add_wifi_ret = ui_state_machine_->add_state(screen_wifi);
    BROOKESIA_CHECK_FALSE_RETURN(add_wifi_ret, false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_music), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_files), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_timer), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_game), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_memo), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_woodfish), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_netease), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_about), false, "Failed to add state");

    auto action_scroll_left = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollLeft);
    auto action_scroll_right = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollRight);
    auto action_scroll_up = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollUp);
    auto action_scroll_down = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollDown);
    auto action_edge_scroll_left = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollLeft);
    auto action_edge_scroll_right = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollRight);
    auto action_edge_scroll_up = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollUp);
    auto action_edge_scroll_down = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollDown);
    auto action_open_cc = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenControlCenter);
    auto action_open_notifications = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenNotifications);
    auto action_open_minus_one = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMinusOne);
    auto action_open_alarm = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlarm);
    auto action_open_weather = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWeather);
    auto action_open_settings = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenSettings);
    auto action_open_camera = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenCamera);
    auto action_open_album = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlbum);
    auto action_open_music = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMusic);
    auto action_open_files = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenFiles);
    auto action_open_timer = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenTimer);
    auto action_open_game = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenGame);
    auto action_open_memo = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMemo);
    auto action_open_woodfish = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWoodfish);
    auto action_open_netease = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenNetease);
    auto action_open_about = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAbout);
    auto action_back_to_emote = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
    auto action_back_to_launcher = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher);
    auto action_back_to_music = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToMusic);
    auto action_back_to_netease = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToNetease);
    auto action_back_to_camera = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToCamera);
    auto action_back_to_cc = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToControlCenter);
    auto action_back_to_notifications = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToNotifications);
    auto action_back_to_minus_one = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToMinusOne);

    screen_settings_ = screen_settings;
    screen_launcher_ = screen_launcher;
    screen_music_ = screen_music;
    screen_files_ = screen_files;
    screen_game_ = screen_game;

    auto add_tr = [this](const std::string &from, const std::string &act, const std::string &to) -> bool {
        return ui_state_machine_->add_transition(from, act, to);
    };

    /* Emote 4-way watch navigation:
       Swipe UP -> ControlCenter, Swipe DOWN -> Notifications,
       Swipe LEFT -> Launcher, Swipe RIGHT -> MinusOne */
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_scroll_left, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_edge_scroll_left, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_scroll_up, screen_control_center->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_edge_scroll_up, screen_control_center->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_cc, screen_control_center->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_scroll_down, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_edge_scroll_down, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_scroll_right, screen_minus_one->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_edge_scroll_right, screen_minus_one->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_minus_one, screen_minus_one->get_name()), false, "Failed to add transition");

    /* Direct app openings from Emote */
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_alarm, screen_alarm->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_weather, screen_weather->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_music, screen_music->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_settings, screen_settings->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_camera, screen_camera->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_album, screen_album->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_files, screen_files->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_timer, screen_timer->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_game, screen_game->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_memo, screen_memo->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_woodfish, screen_woodfish->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_netease, screen_netease->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_about, screen_about->get_name()), false, "Failed to add transition");

    /* ControlCenter transitions (slides up from bottom; dismiss downward) */
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_control_center->get_name(), action_scroll_down, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_control_center->get_name(), action_edge_scroll_down, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_control_center->get_name(), action_edge_scroll_right, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_control_center->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_control_center->get_name(), action_open_settings, screen_settings->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_control_center->get_name(), action_open_alarm, screen_alarm->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_control_center->get_name(), action_open_weather, screen_weather->get_name()), false, "Failed to add transition");

    /* Notifications transitions (slides down from top; dismiss upward) */
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_scroll_up, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_edge_scroll_up, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_edge_scroll_right, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_music, screen_music->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_netease, screen_netease->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_settings, screen_settings->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_settings->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_alarm, screen_alarm->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_timer, screen_timer->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_memo, screen_memo->get_name()), false, "Failed to add transition");

    /* MinusOne transitions (slides right from left; dismiss leftward OR via intuitive left-edge right swipe) */
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_scroll_left, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_edge_scroll_left, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_alarm, screen_alarm->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_music, screen_music->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_timer, screen_timer->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_memo, screen_memo->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_weather, screen_weather->get_name()), false, "Failed to add transition");

    /* Alarm & Weather transitions */
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_launcher->get_name(), action_open_alarm, screen_alarm->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_launcher->get_name(), action_open_weather, screen_weather->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_alarm->get_name(), action_back_to_cc, screen_control_center->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_alarm->get_name(), action_back_to_launcher, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_alarm->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_alarm->get_name(), action_back_to_minus_one, screen_minus_one->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_alarm->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_weather->get_name(), action_back_to_cc, screen_control_center->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_weather->get_name(), action_back_to_launcher, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_weather->get_name(), action_back_to_minus_one, screen_minus_one->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_weather->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");

    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_scroll_right, screen_emote->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_edge_scroll_right, screen_emote->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_settings, screen_settings->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_back_to_emote, screen_emote->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_music, screen_music->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_music->get_name(), action_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_music->get_name(), action_edge_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_music->get_name(), action_back_to_launcher, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_music->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_music->get_name(), action_back_to_minus_one, screen_minus_one->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_music->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_music->get_name(), action_open_settings, screen_settings->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_settings->get_name(), action_back_to_music, screen_music->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_launcher->get_name(), action_open_netease, screen_netease->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_netease->get_name(), action_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_netease->get_name(), action_edge_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_netease->get_name(), action_back_to_launcher, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_netease->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_netease->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_netease->get_name(), action_open_settings, screen_settings->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_settings->get_name(), action_back_to_netease, screen_netease->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_files, screen_files->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_files->get_name(), action_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_files->get_name(), action_edge_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_files->get_name(), action_back_to_launcher, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_timer, screen_timer->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_timer->get_name(), action_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_timer->get_name(), action_edge_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_timer->get_name(), action_back_to_launcher, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_timer->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_timer->get_name(), action_back_to_minus_one, screen_minus_one->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_timer->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_game, screen_game->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_game->get_name(), action_edge_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_game->get_name(), action_back_to_launcher, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_launcher->get_name(), action_open_memo, screen_memo->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_memo->get_name(), action_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_memo->get_name(), action_edge_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_memo->get_name(), action_back_to_launcher, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_memo->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_memo->get_name(), action_back_to_minus_one, screen_minus_one->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_memo->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");

    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_launcher->get_name(), action_open_woodfish, screen_woodfish->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_woodfish->get_name(), action_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_woodfish->get_name(), action_edge_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_woodfish->get_name(), action_back_to_launcher, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_woodfish->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_about, screen_about->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_about->get_name(), action_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_about->get_name(), action_edge_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_about->get_name(), action_back_to_launcher, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );

    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_camera, screen_camera->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_camera->get_name(), action_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_camera->get_name(), action_edge_scroll_right, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );

    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_album, screen_album->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_camera->get_name(), action_open_album, screen_album->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_camera->get_name(), action_back_to_emote, screen_emote->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_album->get_name(), action_back_to_emote, screen_emote->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_album->get_name(), action_back_to_launcher, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_album->get_name(), action_back_to_camera, screen_camera->get_name()
        ), false, "Failed to add transition"
    );

    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_settings->get_name(), action_back_to_emote, screen_emote->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_settings->get_name(), action_back_to_launcher, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_settings->get_name(), action_back_to_cc, screen_control_center->get_name()
        ), false, "Failed to add transition"
    );

    auto action_open_wifi = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWifi);
    auto action_open_wifi_list = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWifiList);
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_wifi_list, screen_wifi_list->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_wifi_list->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    auto action_open_wifi_info = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWifiInfo);
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_emote->get_name(), action_open_wifi_list, screen_wifi_list->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_control_center->get_name(), action_open_wifi_list, screen_wifi_list->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_launcher->get_name(), action_open_wifi_list, screen_wifi_list->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_settings->get_name(), action_open_wifi_list, screen_wifi_list->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi_list->get_name(), action_open_wifi, screen_wifi->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi_list->get_name(), action_open_wifi_info, screen_wifi->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi_list->get_name(), action_scroll_right, screen_settings->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi_list->get_name(), action_edge_scroll_right, screen_settings->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi_list->get_name(), action_back_to_cc, screen_control_center->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi_list->get_name(), action_back_to_emote, screen_emote->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi_list->get_name(), action_back_to_launcher, screen_launcher->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi->get_name(), action_scroll_right, screen_wifi_list->get_name()
        ), false, "Failed to add transition"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        ui_state_machine_->add_transition(
            screen_wifi->get_name(), action_edge_scroll_right, screen_wifi_list->get_name()
        ), false, "Failed to add transition"
    );

    ui_state_machine_->register_transition_finish_callback(
    [this](const std::string & from, const std::string & action, const std::string & to) {
        if (reveal_overlay_ && lv_obj_get_parent(reveal_overlay_) != lv_screen_active()) {
            lv_obj_delete(reveal_overlay_);
        }
        static const std::string kEmote = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
        static const std::string kControlCenter = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::ControlCenter);
        static const std::string kNotifications = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications);
        static const std::string kMinusOne = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne);
        static const std::string kLauncher = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Launcher);
        static const std::string kSettings = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings);
        static const std::string kWifiList = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::WifiList);
        static const std::string kCamera = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera);
        static const std::string kAlbum = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album);
        static const std::string kAlarm = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Alarm);
        static const std::string kWeather = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Weather);
        static const std::string kMusic = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music);
        static const std::string kNetease = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease);
        static const std::string kTimer = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Timer);
        (void)action;

        /* Suppress stray clicks/gestures briefly after discrete page transitions,
           but do NOT lock input while a live follow-the-finger drag is in progress! */
        if (!follow_active_.load(std::memory_order_acquire)) {
            lock_input_for_ms(TRANSITION_INPUT_LOCK_MS);
            cancel_pointer_press();
            gesture_consumed_ = true;
        }

        if (to == kSettings && (from == kEmote || from == kLauncher || from == kControlCenter ||
                                from == kNotifications || from == kMusic || from == kNetease)) {
            settings_entry_screen_ = from;
            BROOKESIA_LOGI("Settings entry recorded: %1%", settings_entry_screen_);
        } else if (to == kWifiList && (from == kEmote || from == kLauncher || from == kSettings ||
                                       from == kControlCenter || from == kNotifications)) {
            wifi_list_entry_screen_ = from;
            BROOKESIA_LOGI("WifiList entry recorded: %1%", wifi_list_entry_screen_);
        } else if (to == kAlbum && (from == kEmote || from == kLauncher || from == kCamera)) {
            album_entry_screen_ = from;
            BROOKESIA_LOGI("Album entry recorded: %1%", album_entry_screen_);
        } else if (to == kAlarm) {
            alarm_entry_screen_ = from;
        } else if (to == kWeather) {
            weather_entry_screen_ = from;
        } else if (to == kMusic && from != kSettings) {
            music_entry_screen_ = from;
        } else if (to == kNetease && from != kSettings) {
            netease_entry_screen_ = from;
        } else if (to == kTimer) {
            timer_entry_screen_ = from;
        } else if (to == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo)) {
            memo_entry_screen_ = from;
        }
        const bool from_music = (from == kMusic && music_motion_app_ == DisplayAction::OpenMusic) ||
                                (from == kNetease && music_motion_app_ == DisplayAction::OpenNetease);
        if (from_music && to != kSettings) music_motion_app_ = DisplayAction::Max;
        if (from == kNotifications) {
            notification_motion_page_ = esp_timer_get_time() < notification_entry_deadline_us_ ? to : "";
            notification_entry_deadline_us_ = 0;
        } else if (to == kNotifications && notification_motion_page_ == from) {
            notification_motion_page_.clear();
            animate_caller_reveal(notification_entry_origin_, false, false, {});
        }

        const bool is_emote = (to == kEmote);
        const bool keep_awake = suppress_next_agent_sleep_.exchange(false, std::memory_order_acq_rel);
        ai_agents_set_conversation_enabled(is_emote || keep_awake);
        if (!is_emote && (from == kEmote) && !keep_awake) {
            ai_agents_sleep_after_navigation();
        }
    });

    auto pre_execute_callback =
        [this](const lib_utils::TaskScheduler::Group & group, lib_utils::TaskScheduler::TaskId id,
    lib_utils::TaskScheduler::TaskType type) {
        BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
        esp_lv_adapter_lock(-1);
    };
    auto post_execute_callback =
        [this](const lib_utils::TaskScheduler::Group & group, lib_utils::TaskScheduler::TaskId id,
    lib_utils::TaskScheduler::TaskType type, bool success) {
        BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
        esp_lv_adapter_unlock();
    };
    auto start_ret = ui_state_machine_->start({
        .task_scheduler = task_scheduler_,
        .task_group_name = TASK_GROUP_NAME,
        .task_group_config = {
            .pre_execute_callback = pre_execute_callback,
            .post_execute_callback = post_execute_callback,
        },
        .initial_state = screen_emote->get_name(),
    });
    BROOKESIA_CHECK_FALSE_RETURN(start_ret, false, "Failed to start state machine");

    return true;
}

bool Display::trigger_ui_action(const std::string &action)
{
    if (watch_intercom::foreground_call() || watch_intercom::monitor_page_visible()) return false;
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_NULL_RETURN(ui_state_machine_, false, "State machine is not created");

    static const std::string kEmote = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
    static const std::string kControlCenter = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::ControlCenter);
    static const std::string kNotifications = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications);
    static const std::string kMinusOne = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne);
    static const std::string kAlarm = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Alarm);
    static const std::string kWeather = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Weather);
    static const std::string kLauncher = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Launcher);
    static const std::string kSettings = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings);
    static const std::string kCamera = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera);
    static const std::string kAlbum = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album);
    static const std::string kWifi = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Wifi);
    static const std::string kWifiList = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::WifiList);
    static const std::string kMusic = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music);
    static const std::string kNetease = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease);
    static const std::string kFiles = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Files);
    static const std::string kTimer = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Timer);
    static const std::string kGame = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Game);
    static const std::string kAbout = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::About);

    static const std::string kScrollLeft = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollLeft);
    static const std::string kScrollRight = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollRight);
    static const std::string kScrollUp = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollUp);
    static const std::string kScrollDown = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollDown);
    static const std::string kEdgeScrollLeft = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollLeft);
    static const std::string kEdgeScrollUp = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollUp);
    static const std::string kEdgeScrollRight = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollRight);
    static const std::string kEdgeScrollDown = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollDown);

    const std::string cur = ui_state_machine_->get_current_state();
    std::string mapped_action = action;

    // A queued gesture can outlive the page when a remote action takes over.
    // Screen objects persist, but their child controls may have been destroyed.
    const auto dispatch_local = [this, &cur](auto callback) {
        return send_display_task([this, origin = cur, callback]() {
            if (current_screen_name() == origin) callback();
        });
    };

    auto map_caller_back = [&](const std::string &entry, const std::string &fallback) -> std::string {
        if (entry == kControlCenter) return BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToControlCenter);
        if (entry == kNotifications) return BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToNotifications);
        if (entry == kMinusOne) return BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToMinusOne);
        if (entry == kEmote) return BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
        if (entry == kLauncher) return BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher);
        return fallback;
    };

    if (cur == kGame) {
        int dir = -1;
        if (action == kScrollLeft || action == kEdgeScrollLeft) {
            dir = 0;
        } else if (action == kScrollRight) {
            dir = 1;
        } else if (action == kScrollUp || action == kEdgeScrollUp) {
            dir = 2;
        } else if (action == kScrollDown || action == kEdgeScrollDown) {
            dir = 3;
        }
        if (dir >= 0 && screen_game_ != nullptr) {
            return dispatch_local([this, dir]() {
                if (screen_game_ != nullptr) {
                    screen_game_->move_dir(dir);
                }
            });
        }
    }

    if (cur == kSettings &&
            ((action == kScrollRight) || (action == kEdgeScrollRight) || (action == kEdgeScrollDown))) {
        if ((screen_settings_ != nullptr) && screen_settings_->is_subpage_open()) {
            return dispatch_local([this]() {
                if (screen_settings_ != nullptr) {
                    screen_settings_->handle_back();
                }
            });
        }
        mapped_action = (settings_entry_screen_ == kControlCenter)
                            ? BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToControlCenter)
                            : ((settings_entry_screen_ == kLauncher)
                                   ? BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher)
                                   : BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote));
        if (settings_entry_screen_ == kNotifications) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToNotifications);
        } else if (settings_entry_screen_ == kMusic) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToMusic);
        } else if (settings_entry_screen_ == kNetease) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToNetease);
        }
        BROOKESIA_LOGI("Settings exit -> %1% (entry='%2%')", mapped_action, settings_entry_screen_);
    } else if (cur == kWifiList && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (wifi_list_entry_screen_ == kControlCenter) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToControlCenter);
        } else if (wifi_list_entry_screen_ == kEmote) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
        } else if (wifi_list_entry_screen_ == kLauncher) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher);
        } else if (wifi_list_entry_screen_ == kNotifications) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToNotifications);
        }
        BROOKESIA_LOGI("WifiList exit -> %1% (entry='%2%')", mapped_action, wifi_list_entry_screen_);
    } else if (cur == kAlarm && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (screen_alarm_ != nullptr && screen_alarm_->is_editor_open()) {
            return dispatch_local([this]() {
                if (screen_alarm_ != nullptr) {
                    screen_alarm_->handle_back();
                }
            });
        }
        mapped_action = map_caller_back(alarm_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
    } else if (cur == kWeather && ((action == kScrollLeft) || (action == kEdgeScrollLeft))) {
        if (screen_weather_ != nullptr) {
            return dispatch_local([this]() {
                if (screen_weather_ != nullptr) {
                    screen_weather_->handle_swipe_left();
                }
            });
        }
    } else if (cur == kWeather && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (screen_weather_ != nullptr && screen_weather_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_weather_ != nullptr) {
                    screen_weather_->handle_back();
                }
            });
        }
        mapped_action = map_caller_back(weather_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
    } else if (cur == kMusic && ((action == kScrollLeft) || (action == kEdgeScrollLeft))) {
        if (screen_music_ != nullptr && !screen_music_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_music_ != nullptr) {
                    screen_music_->handle_swipe_left();
                }
            });
        }
    } else if (cur == kMusic && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if ((screen_music_ != nullptr) && screen_music_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_music_ != nullptr) {
                    screen_music_->handle_back();
                }
            });
        }
        if (music_entry_screen_ == kNotifications || music_entry_screen_ == kMinusOne || music_entry_screen_ == kEmote) {
            mapped_action = map_caller_back(music_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
        }
    } else if (cur == kNetease && ((action == kScrollLeft) || (action == kEdgeScrollLeft))) {
        if (screen_netease_ != nullptr && screen_netease_->can_swipe_left()) {
            return dispatch_local([this]() {
                if (screen_netease_ != nullptr) {
                    screen_netease_->handle_swipe_left();
                }
            });
        }
    } else if (cur == kNetease && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (screen_netease_ != nullptr && screen_netease_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_netease_ != nullptr) {
                    screen_netease_->handle_back();
                }
            });
        }
        mapped_action = map_caller_back(netease_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
    } else if (cur == kTimer && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (timer_entry_screen_ == kNotifications || timer_entry_screen_ == kMinusOne || timer_entry_screen_ == kEmote) {
            mapped_action = map_caller_back(timer_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
        }
    } else if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo) &&
               ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (memo_entry_screen_ == kNotifications || memo_entry_screen_ == kMinusOne || memo_entry_screen_ == kEmote) {
            mapped_action = map_caller_back(memo_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
        }
    } else if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish) &&
               ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (screen_woodfish_ != nullptr && screen_woodfish_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_woodfish_ != nullptr) {
                    screen_woodfish_->handle_back();
                }
            });
        }
    } else if (cur == kFiles && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if ((screen_files_ != nullptr) && screen_files_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_files_ != nullptr) {
                    screen_files_->handle_back();
                }
            });
        }
    } else if (cur == kAlbum && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (screen_album_ != nullptr && screen_album_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_album_ != nullptr) {
                    screen_album_->handle_back();
                }
            });
        }
        mapped_action = (album_entry_screen_ == kCamera) ? BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToCamera)
                        : map_caller_back(album_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
        BROOKESIA_LOGI("Album exit -> %1% (entry='%2%')", mapped_action, album_entry_screen_);
    }

    const bool is_plain_swipe = (mapped_action == kScrollUp) || (mapped_action == kScrollDown) ||
                                (mapped_action == kScrollLeft);
    if ((cur == kLauncher || cur == kSettings) && (mapped_action == kScrollRight) &&
            ((esp_timer_get_time() - last_scroll_us_.load(std::memory_order_acquire)) < 220000)) {
        return true;
    }
    if (cur == kControlCenter && (mapped_action == kScrollUp || mapped_action == kScrollLeft ||
                                  mapped_action == kScrollRight || mapped_action == kEdgeScrollUp)) {
        return true;
    }
    if (cur == kNotifications && (mapped_action == kScrollDown || mapped_action == kScrollLeft ||
                                  mapped_action == kScrollRight || mapped_action == kEdgeScrollDown)) {
        return true;
    }
    if (cur == kMinusOne && (mapped_action == kScrollUp || mapped_action == kScrollDown ||
                             mapped_action == kScrollRight)) {
        return true;
    }
    if (is_plain_swipe &&
            ((cur == kLauncher) || (cur == kCamera) || (cur == kWifiList) || (cur == kWifi) ||
                (cur == kSettings) || (cur == kAlbum) || (cur == kMusic) || (cur == kNetease) || (cur == kFiles) ||
                (cur == kTimer) || (cur == kAbout) || (cur == kAlarm) || (cur == kWeather) ||
                (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo)) ||
                (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish)))) {
        return true;
    }

    /* Silently ignore no-op/duplicate actions (e.g. rapid double-taps or unused swipes)
       so the UI stays responsive without spamming state-machine error logs. */
    static const std::string kOpenCamera = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenCamera);
    static const std::string kOpenAlbum = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlbum);
    static const std::string kOpenSettings = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenSettings);
    static const std::string kOpenControlCenter = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenControlCenter);
    static const std::string kOpenNotifications = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenNotifications);
    static const std::string kOpenMinusOne = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMinusOne);
    static const std::string kOpenAlarm = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlarm);
    static const std::string kOpenWeather = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWeather);
    static const std::string kOpenWifiList = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWifiList);
    static const std::string kOpenWifi = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWifi);
    static const std::string kOpenMusic = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMusic);
    static const std::string kOpenFiles = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenFiles);
    static const std::string kOpenTimer = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenTimer);
    static const std::string kOpenGame = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenGame);
    static const std::string kOpenMemo = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMemo);
    static const std::string kOpenWoodfish = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWoodfish);
    static const std::string kOpenNetease = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenNetease);
    static const std::string kOpenAbout = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAbout);
    static const std::string kBackToCamera = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToCamera);
    static const std::string kBackToLauncher = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher);
    static const std::string kBackToEmote = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
    if ((cur == kEmote && mapped_action == kBackToEmote) ||
        (cur == kControlCenter && mapped_action == kOpenControlCenter) ||
        (cur == kNotifications && mapped_action == kOpenNotifications) ||
        (cur == kMinusOne && mapped_action == kOpenMinusOne) ||
        (cur == kAlarm && mapped_action == kOpenAlarm) ||
        (cur == kWeather && mapped_action == kOpenWeather) ||
        (cur == kCamera && (mapped_action == kOpenCamera || mapped_action == kBackToCamera)) ||
        (cur == kAlbum && (mapped_action == kOpenAlbum || mapped_action == kScrollRight)) ||
        (cur == kSettings && mapped_action == kOpenSettings) ||
        (cur == kWifiList && mapped_action == kOpenWifiList) ||
        (cur == kWifi && mapped_action == kOpenWifi) ||
        (cur == kMusic && mapped_action == kOpenMusic) ||
        (cur == kFiles && mapped_action == kOpenFiles) ||
        (cur == kTimer && mapped_action == kOpenTimer) ||
        (cur == kGame && mapped_action == kOpenGame) ||
        (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo) && mapped_action == kOpenMemo) ||
        (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish) && mapped_action == kOpenWoodfish) ||
        (cur == kNetease && mapped_action == kOpenNetease) ||
        (cur == kAbout && mapped_action == kOpenAbout) ||
        (cur == kLauncher && mapped_action == kBackToLauncher)) {
        return true;
    }

    const bool returning_music = (cur == kMusic && music_motion_app_ == DisplayAction::OpenMusic) ||
                                 (cur == kNetease && music_motion_app_ == DisplayAction::OpenNetease);
    if (returning_music && mapped_action == kBackToEmote) {
        if (send_display_task([this, cur, mapped_action]() {
            if (current_screen_name() != cur || reveal_overlay_) return;
            music_motion_app_ = DisplayAction::Max;
            auto go_back = [this, cur, mapped_action]() {
                if (current_screen_name() == cur) trigger_ui_action(mapped_action);
            };
            if (!animate_caller_reveal(lv_area_t{100, 42, 259, 85}, true, false, go_back)) go_back();
        })) return true;
    }
    auto result = ui_state_machine_->trigger_action(mapped_action);
    BROOKESIA_CHECK_FALSE_RETURN(result, false, "Failed to trigger action '%1%' in state '%2%'", mapped_action, cur);

    BROOKESIA_LOGI("Triggered UI action: %1%", mapped_action);
    return true;
}

void Display::reveal_action(lv_event_t *event, DisplayAction action)
{
    auto *anchor = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
    reveal_from(anchor, [this, action] {
        trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(action));
    });
}

void Display::reveal_emote_music(DisplayAction action)
{
    if (!is_click_allowed() || reveal_overlay_) return;
    auto finish = [this, action]() {
        if (current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) return;
        music_motion_app_ = action;
        if (!trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(action))) {
            music_motion_app_ = DisplayAction::Max;
            if (!watch_intercom::overlay_visible()) set_active_source_role(DrawSource::Emote);
        }
    };
    const uint8_t *frame = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
    if (!brookesia_emote_get_frozen_frame(&frame, &w, &h) || !frame || !w || !h) {
        finish();
    } else if (!set_active_source_role(DrawSource::Lvgl, [this, finish]() {
        if (current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) return;
        if (!animate_caller_reveal(lv_area_t{100, 42, 259, 85}, true, true, finish)) finish();
    })) {
        finish();
    } else {
        lock_input_for_ms(210);
    }
}

// LVGL's void lv_obj_delete_delayed cannot report an allocation failure.
// In that case remove the input-blocking sheet immediately.
static void retire_reveal_sheet(lv_obj_t *sheet, uint32_t delay_ms)
{
    lv_anim_t cleanup;
    lv_anim_init(&cleanup);
    lv_anim_set_var(&cleanup, sheet);
    lv_anim_set_duration(&cleanup, 1);
    lv_anim_set_delay(&cleanup, delay_ms);
    lv_anim_set_completed_cb(&cleanup, lv_obj_delete_anim_completed_cb);
    if (!lv_anim_start(&cleanup)) lv_obj_delete(sheet);
}

bool Display::animate_caller_reveal(const lv_area_t &origin, bool use_emote, bool opening, std::function<void()> finished)
{
    if (reveal_overlay_ || watch_intercom::foreground_call() || watch_intercom::monitor_page_visible()) return false;
    const uint8_t *frame = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
    if (use_emote && (!brookesia_emote_get_frozen_frame(&frame, &w, &h) || !frame || !w || !h)) return false;
    auto *overlay = reveal_overlay_ = lv_obj_create(lv_screen_active());
    if (!overlay) return false;
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(overlay, [](lv_event_t *event) {
        auto &self = *static_cast<Display *>(lv_event_get_user_data(event));
        self.reveal_overlay_ = nullptr;
        self.reveal_open_ = {};
    }, LV_EVENT_DELETE, this);
    if (frame) {
        music_motion_emote_.header.magic = LV_IMAGE_HEADER_MAGIC;
        music_motion_emote_.header.cf = LV_COLOR_FORMAT_RGB565;
        music_motion_emote_.header.w = w;
        music_motion_emote_.header.h = h;
        music_motion_emote_.header.stride = w * 2;
        music_motion_emote_.data_size = w * h * 2;
        music_motion_emote_.data = frame;
        lv_image_cache_drop(&music_motion_emote_);
        auto *backdrop = lv_image_create(overlay);
        if (!backdrop) {
            lv_obj_delete(overlay);
            return false;
        }
        lv_image_set_src(backdrop, &music_motion_emote_);
    }
    auto *disc = lv_obj_create(overlay);
    if (!disc) {
        lv_obj_delete(overlay);
        return false;
    }
    lv_obj_remove_style_all(disc);
    lv_obj_remove_flag(disc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(disc, watch_ui::lv_col(watch_ui::theme().bg), 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    reveal_origin_ = origin;
    reveal_open_ = std::move(finished);
    pending_touch_frame_us_ = esp_timer_get_time();
    constexpr uint32_t duration = 145;
    lock_input_for_ms(duration + 10);
    const bool started = watch_ui::animate_progress(disc, this, opening ? 0 : 256, opening ? 256 : 0, duration,
        [](lv_anim_t *anim, int32_t progress) {
            auto &self = *static_cast<Display *>(lv_anim_get_user_data(anim));
            auto *shape = static_cast<lv_obj_t *>(anim->var);
            if (lv_obj_get_child_count(self.reveal_overlay_) == 2) {
                watch_ui::position_disc_reveal(shape, self.reveal_origin_, progress);
            } else {
                watch_ui::position_card_reveal(shape, self.reveal_origin_, 20, progress);
            }
        }, [](lv_anim_t *anim) {
            auto &self = *static_cast<Display *>(lv_anim_get_user_data(anim));
            auto done = std::move(self.reveal_open_);
            const bool active = lv_obj_get_parent(self.reveal_overlay_) == lv_screen_active();
            retire_reveal_sheet(self.reveal_overlay_, 35);
            if (active && done && !watch_intercom::foreground_call() && !watch_intercom::monitor_page_visible()) done();
        });
    if (!started) lv_obj_delete(overlay);
    return started;
}

void Display::reveal_from(lv_obj_t *anchor, std::function<void()> open, uint32_t duration_ms)
{
    if (!is_click_allowed() || reveal_overlay_ || watch_intercom::foreground_call() ||
        watch_intercom::monitor_page_visible()) return;
    lv_obj_get_coords(anchor, &reveal_origin_);
    constexpr int32_t last = round_ui::kScreenSize - 1;
    auto &area = reveal_origin_;
    area.x1 = std::clamp<int32_t>(area.x1, 0, last);
    area.y1 = std::clamp<int32_t>(area.y1, 0, last);
    area.x2 = std::clamp(area.x2, area.x1, last);
    area.y2 = std::clamp(area.y2, area.y1, last);
    reveal_color_ = lv_obj_get_style_bg_opa(anchor, LV_PART_MAIN) > LV_OPA_20
                  ? lv_obj_get_style_bg_color(anchor, LV_PART_MAIN)
                  : watch_ui::lv_col(watch_ui::theme().surface_hi);
    reveal_open_ = [this, open = std::move(open), origin = reveal_origin_, caller = current_screen_name()]() {
        if (current_screen_name() != caller) return;
        if (caller == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications)) {
            notification_entry_origin_ = origin;
            notification_entry_deadline_us_ = esp_timer_get_time() + 500000;
        }
        if (open) open();
    };
    pending_touch_frame_us_ = esp_timer_get_time();
    auto *overlay = reveal_overlay_ = lv_obj_create(lv_screen_active());
    if (!overlay) {
        auto action = std::move(reveal_open_);
        if (action) action();
        return;
    }
    lv_obj_remove_style_all(overlay);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(overlay, [](lv_event_t *event) {
        auto &self = *static_cast<Display *>(lv_event_get_user_data(event));
        self.reveal_overlay_ = nullptr;
        self.reveal_open_ = {};
    }, LV_EVENT_DELETE, this);
    lock_input_for_ms(duration_ms + 30);
    auto finish = [](lv_anim_t *anim) {
        auto *self = static_cast<Display *>(lv_anim_get_user_data(anim));
        auto *sheet = self->reveal_overlay_;
        auto open = std::move(self->reveal_open_);
        // Leave the full sheet up until the destination appears, including when page loading is queued.
        const bool active = lv_obj_get_parent(sheet) == lv_screen_active();
        retire_reveal_sheet(sheet, 40);
        if (active && !watch_intercom::foreground_call() &&
            !watch_intercom::monitor_page_visible() && open) open();
    };
    if (!watch_ui::animate_progress(overlay, this, 0, 256, duration_ms,
            [](lv_anim_t *anim, int32_t progress) {
                auto &self = *static_cast<Display *>(lv_anim_get_user_data(anim));
                auto *sheet = self.reveal_overlay_;
                watch_ui::position_card_reveal(sheet, self.reveal_origin_, 20, progress);
                lv_obj_set_style_bg_color(sheet, lv_color_mix(watch_ui::lv_col(watch_ui::theme().bg),
                                          self.reveal_color_, progress * 255 / 256), 0);
            }, finish)) {
        auto action = std::move(reveal_open_);
        lv_obj_delete(overlay);
        if (action) action();
    }
}

/* True 1:1 follow-the-finger overlay thresholds (touch pixels).
   Keep commit threshold comfortable (54 px) so swiping left from the center of the
   360 px round screen commits reliably without bouncing back. */
namespace {
constexpr int kFollowStartPx = 18;
constexpr int kLauncherOpenPx = 26;

constexpr bool can_open_launcher(int dx, int dy, bool from_top)
{
    const int horizontal = -dx;
    if (from_top) return horizontal >= 55 && std::abs(dy) <= 8;
    return horizontal >= kLauncherOpenPx && horizontal * 10 > std::abs(dy) * 19;
}

static_assert(!can_open_launcher(-15, 30, false) && !can_open_launcher(-42, 6, true));
static_assert(can_open_launcher(-42, 6, false) && can_open_launcher(-58, -5, true));
constexpr int kFollowCommitPx = 54;
constexpr int kFollowFlickMinPx = 24;
constexpr float kFollowFlickSpeed = 0.30f;
}  // namespace

void Display::apply_follow_offset(int offset)
{
    if (follow_offset_.exchange(offset, std::memory_order_relaxed) == offset) {
        return;
    }
    if (auto *disp = LvglDisplaySource::get_instance().display()) {
        if (auto *refresh = lv_display_get_refr_timer(disp)) lv_timer_ready(refresh);
    }
    const int mode = follow_mode_.load(std::memory_order_relaxed);
    if (mode == 1 || mode == 3) {
        screen_control_center_->set_drag_offset(offset);
    } else if (mode == 2 || mode == 4) {
        screen_launcher_->set_drag_offset(offset);
    } else if (mode == 5 || mode == 6) {
        screen_notifications_->set_drag_offset(offset);
    } else if (mode == 7 || mode == 8) {
        screen_minus_one_->set_drag_offset(offset);
    } else if (mode == kFollowNotificationContent) {
        screen_notifications_->set_short_drag_offset(offset);
    }
}

bool Display::handle_follow_pressing(const GestureInfo &info)
{
    if (!follow_active_.load(std::memory_order_acquire)) {
        if (gesture_consumed_) {
            return false;
        }
        const int dx = info.stop_x - info.start_x;
        const int dy = info.stop_y - info.start_y;
        const int adx = std::abs(dx);
        const int ady = std::abs(dy);
        if (adx < kFollowStartPx && ady < kFollowStartPx) {
            return false;
        }

        const std::string cur = ui_state_machine_->get_current_state();
        static const std::string kEmote = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
        static const std::string kCC = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::ControlCenter);
        static const std::string kNotif = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications);
        static const std::string kMinus = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne);
        static const std::string kLauncher = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Launcher);
        if (cur == kEmote) {
            if (dy <= -kFollowStartPx && ady * 10 > adx * 13) {
                /* Emote -> pull UP -> ControlCenter follows 1:1 from bottom (+360..0) */
                const int init_off = std::clamp(round_ui::kScreenSize + dy, 0, round_ui::kScreenSize);
                follow_start_pos_ = info.start_y;
                follow_mode_.store(1, std::memory_order_release);
                follow_offset_.store(init_off, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                if (!trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenControlCenter))) {
                    follow_active_.store(false, std::memory_order_release);
                    follow_mode_.store(0, std::memory_order_relaxed);
                    return false;
                }
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                return true;
            }
            if (dy >= kFollowStartPx && ady * 10 > adx * 13) {
                /* Emote -> pull DOWN -> Notifications follows 1:1 from top (-360..0) */
                const int init_off = std::clamp(-round_ui::kScreenSize + dy, -round_ui::kScreenSize, 0);
                follow_start_pos_ = info.start_y;
                follow_mode_.store(5, std::memory_order_release);
                follow_offset_.store(init_off, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                if (!trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenNotifications))) {
                    follow_active_.store(false, std::memory_order_release);
                    follow_mode_.store(0, std::memory_order_relaxed);
                    return false;
                }
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                return true;
            }
            if (dx >= kFollowStartPx && adx * 10 > ady * 13) {
                /* Emote -> pull RIGHT -> MinusOne follows 1:1 from left (-360..0) */
                const int init_off = std::clamp(-round_ui::kScreenSize + dx, -round_ui::kScreenSize, 0);
                follow_start_pos_ = info.start_x;
                follow_mode_.store(7, std::memory_order_release);
                follow_offset_.store(init_off, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                if (!trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMinusOne))) {
                    follow_active_.store(false, std::memory_order_release);
                    follow_mode_.store(0, std::memory_order_relaxed);
                    return false;
                }
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                return true;
            }
            const bool from_top = (info.start_area & static_cast<uint8_t>(GestureArea::TopEdge)) != 0;
            if (can_open_launcher(dx, dy, from_top)) {
                /* Emote -> pull LEFT -> Launcher follows 1:1 from right (+360..0) */
                const int init_off = std::clamp(round_ui::kScreenSize + dx, 0, round_ui::kScreenSize);
                follow_start_pos_ = info.start_x;
                follow_mode_.store(2, std::memory_order_release);
                follow_offset_.store(init_off, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                if (!trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollLeft))) {
                    follow_active_.store(false, std::memory_order_release);
                    follow_mode_.store(0, std::memory_order_relaxed);
                    return false;
                }
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                return true;
            }
        } else if (cur == kCC) {
            if (screen_control_center_ && screen_control_center_->is_at_top() &&
                !screen_control_center_->owns_slider(info.start_x, info.start_y) &&
                dy >= 18 && ady * 10 > adx * 13) {
                /* ControlCenter -> pull DOWN -> dismiss 1:1 downward (0..+360) */
                const int init_off = std::clamp(dy, 0, round_ui::kScreenSize);
                follow_start_pos_ = info.start_y;
                follow_mode_.store(3, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                apply_follow_offset(init_off);
                return true;
            }
        } else if (cur == kNotif) {
            if (screen_notifications_ && screen_notifications_->can_drag_to_close(info.start_x, info.start_y) &&
                dy <= -kFollowStartPx && ady * 10 > adx * 13) {
                /* Only a drag starting at the bottom handle can close the drawer. */
                const int init_off = std::clamp(dy, -round_ui::kScreenSize, 0);
                follow_start_pos_ = info.start_y;
                follow_mode_.store(6, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                apply_follow_offset(init_off);
                return true;
            }
            if (ady >= kFollowStartPx && ady * 10 > adx * 13 &&
                screen_notifications_->can_drag_short_content(info.start_x, info.start_y)) {
                follow_start_pos_ = info.start_y;
                follow_mode_.store(kFollowNotificationContent, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                apply_follow_offset(std::clamp(dy / 2, -36, 36));
                return true;
            }
        } else if (cur == kMinus) {
            const bool strong_hor = (dx <= -22 && adx * 10 > ady * 11);
            const bool scrolling_ver = (esp_timer_get_time() - last_scroll_us_.load(std::memory_order_acquire)) < 120000;
            if ((strong_hor || (!scrolling_ver && dx <= -16 && adx > ady))) {
                /* MinusOne -> pull LEFT -> dismiss 1:1 leftward (0..-360) */
                const int init_off = std::clamp(dx, -round_ui::kScreenSize, 0);
                follow_start_pos_ = info.start_x;
                follow_mode_.store(8, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                apply_follow_offset(init_off);
                return true;
            }
        } else if (cur == kLauncher) {
            const bool strong_hor = (dx >= 22 && adx * 10 > ady * 11);
            const bool scrolling_ver = (esp_timer_get_time() - last_scroll_us_.load(std::memory_order_acquire)) < 120000;
            if ((strong_hor || (!scrolling_ver && dx >= 16 && adx > ady))) {
                /* Launcher -> pull RIGHT -> dismiss 1:1 rightward (0..+360) */
                const int init_off = std::clamp(dx, 0, round_ui::kScreenSize);
                follow_start_pos_ = info.start_x;
                follow_mode_.store(4, std::memory_order_release);
                follow_active_.store(true, std::memory_order_release);
                gesture_consumed_ = true;
                pending_touch_frame_us_ = gesture_sample_us_;
                cancel_pointer_press();
                apply_follow_offset(init_off);
                return true;
            }
        }
        return false;
    }

    const int mode = follow_mode_.load(std::memory_order_acquire);
    int off = 0;
    if (mode == 1) {
        const int dy = info.stop_y - follow_start_pos_;
        off = std::clamp(round_ui::kScreenSize + dy, 0, round_ui::kScreenSize);
    } else if (mode == 2) {
        const int dx = info.stop_x - follow_start_pos_;
        off = std::clamp(round_ui::kScreenSize + dx, 0, round_ui::kScreenSize);
    } else if (mode == 3) {
        const int dy = info.stop_y - follow_start_pos_;
        off = std::clamp(dy, 0, round_ui::kScreenSize);
    } else if (mode == kFollowNotificationContent) {
        off = std::clamp((info.stop_y - follow_start_pos_) / 2, -36, 36);
    } else if (mode == 4) {
        const int dx = info.stop_x - follow_start_pos_;
        off = std::clamp(dx, 0, round_ui::kScreenSize);
    } else if (mode == 5) {
        const int dy = info.stop_y - follow_start_pos_;
        off = std::clamp(-round_ui::kScreenSize + dy, -round_ui::kScreenSize, 0);
    } else if (mode == 6) {
        const int dy = info.stop_y - follow_start_pos_;
        off = std::clamp(dy, -round_ui::kScreenSize, 0);
    } else if (mode == 7) {
        const int dx = info.stop_x - follow_start_pos_;
        off = std::clamp(-round_ui::kScreenSize + dx, -round_ui::kScreenSize, 0);
    } else if (mode == 8) {
        const int dx = info.stop_x - follow_start_pos_;
        off = std::clamp(dx, -round_ui::kScreenSize, 0);
    }
    apply_follow_offset(off);
    return true;
}

void Display::handle_follow_release(const GestureInfo &info, bool interrupted)
{
    const int mode = follow_mode_.load(std::memory_order_acquire);
    int delta = 0;
    if (mode == 1) {
        delta = follow_start_pos_ - info.stop_y;
    } else if (mode == 2) {
        delta = follow_start_pos_ - info.stop_x;
    } else if (mode == 3) {
        delta = info.stop_y - follow_start_pos_;
    } else if (mode == 4) {
        delta = info.stop_x - follow_start_pos_;
    } else if (mode == 5) {
        delta = info.stop_y - follow_start_pos_;
    } else if (mode == 6) {
        delta = follow_start_pos_ - info.stop_y;
    } else if (mode == 7) {
        delta = info.stop_x - follow_start_pos_;
    } else if (mode == 8) {
        delta = follow_start_pos_ - info.stop_x;
    }
    const bool is_vertical = (mode == 1 || mode == 3 || mode == 5 || mode == 6);
    const int cross_axis = is_vertical ? std::abs(info.stop_x - info.start_x) :
                           std::abs(info.stop_y - info.start_y);
    const bool opening = mode == 1 || mode == 2 || mode == 5 || mode == 7;
    // Keep the current panel open when the gesture was interrupted.
    const bool commit = interrupted ? opening : (delta > cross_axis && ((delta >= kFollowCommitPx) ||
                        (delta >= kFollowFlickMinPx && info.speed_px_per_ms >= kFollowFlickSpeed)));

    follow_settling_ = true;
    follow_settling_since_us_ = esp_timer_get_time();
    if (!interrupted) handle_follow_pressing(info);
    auto settle = [this, mode, commit]() {
        if (!is_follow_drag() || !follow_settling_ || follow_mode_.load(std::memory_order_acquire) != mode) {
            return;
        }
        follow_active_.store(false, std::memory_order_release);
        follow_mode_.store(0, std::memory_order_relaxed);
        follow_offset_.store(0, std::memory_order_relaxed);
        if (mode == 1 || mode == 3) {
            screen_control_center_->settle_drag(commit, mode == 3);
        } else if (mode == 2 || mode == 4) {
            screen_launcher_->settle_drag(commit, mode == 4);
        } else if (mode == 5 || mode == 6) {
            screen_notifications_->settle_drag(commit, mode == 6);
        } else if (mode == 7 || mode == 8) {
            screen_minus_one_->settle_drag(commit, mode == 8);
        } else if (mode == kFollowNotificationContent) {
            screen_notifications_->settle_short_drag();
        }
    };
    // Opening can still have a queued screen load; an already visible screen can settle now.
    if (!opening || !send_display_task(settle)) {
        settle();
    }
}

DisplayAction Display::get_ui_action_from_gesture(const GestureInfo &info) const
{
    const auto current = ui_state_machine_->get_current_state();
    const auto from_edge = [&info](GestureArea area) {
        return (info.start_area & static_cast<uint8_t>(area)) != 0;
    };
    const bool back_edge = info.direction == GestureDirection::Right && from_edge(GestureArea::LeftEdge);
    const int dx = info.stop_x - info.start_x;
    const int dy = info.stop_y - info.start_y;
    const bool deliberate_edge_back = back_edge && dx * 10 > std::abs(dy) * 15;

    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Launcher)) {
        if (info.direction == GestureDirection::Right) return DisplayAction::ScrollRight;
        return DisplayAction::Max;
    }
    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne)) {
        if (info.direction == GestureDirection::Left) return DisplayAction::ScrollLeft;
        return DisplayAction::Max;
    }
    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::ControlCenter)) {
        return back_edge && !screen_control_center_->owns_slider(info.start_x, info.start_y) &&
               !screen_control_center_->owns_status_swipe(info.start_x, info.start_y) ?
               DisplayAction::EdgeScrollRight : DisplayAction::Max;
    }
    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications)) {
        return back_edge && !screen_notifications_->owns_slider(info.start_x, info.start_y) &&
               !screen_notifications_->owns_notice_swipe(info.start_x, info.start_y) ?
               DisplayAction::EdgeScrollRight : DisplayAction::Max;
    }
    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
        return DisplayAction::Max;
    }
    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Game)) {
        switch (info.direction) {
        case GestureDirection::Left: return DisplayAction::ScrollLeft;
        case GestureDirection::Right: return back_edge ? DisplayAction::EdgeScrollRight : DisplayAction::ScrollRight;
        case GestureDirection::Up: return DisplayAction::ScrollUp;
        case GestureDirection::Down: return DisplayAction::ScrollDown;
        default: return DisplayAction::Max;
        }
    }
    if (!deliberate_edge_back && pointer_indev_ != nullptr && lv_indev_get_scroll_obj(pointer_indev_) != nullptr) {
        return DisplayAction::Max;
    }

    const lv_point_t start{info.start_x, info.start_y};
    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings)) {
        if (screen_settings_->owns_drag_at(start)) {
            return DisplayAction::Max;
        }
        if (info.direction == GestureDirection::Down && from_edge(GestureArea::TopEdge)) {
            return DisplayAction::EdgeScrollDown;
        }
    } else if ((current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music) && screen_music_->owns_drag_at(start)) ||
               (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease) && screen_netease_->owns_drag_at(start)) ||
               (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Files) && screen_files_->owns_drag_at(start)) ||
               (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo) && screen_memo_->owns_drag_at(start)) ||
               (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album) &&
                (screen_album_->is_zoomed() || screen_album_->owns_video_seek_at(start)))) {
        return DisplayAction::Max;
    }

    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music) &&
        info.direction == GestureDirection::Left && !screen_music_->is_subview_open()) {
        return DisplayAction::ScrollLeft;
    }
    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease) &&
        info.direction == GestureDirection::Left && screen_netease_->can_swipe_left()) {
        return DisplayAction::ScrollLeft;
    }
    if (back_edge) {
        return DisplayAction::EdgeScrollRight;
    }
    if (info.direction == GestureDirection::Right) {
        return DisplayAction::ScrollRight;
    }
    return DisplayAction::Max;
}

bool Display::send_camera_task(esp_brookesia::lib_utils::TaskScheduler::OnceTask &&task, int delay_ms)
{
    return task_scheduler_ && (delay_ms > 0
        ? task_scheduler_->post_delayed(std::move(task), delay_ms, nullptr, CAMERA_TASK_GROUP)
        : task_scheduler_->post(std::move(task), nullptr, CAMERA_TASK_GROUP));
}

bool Display::refresh_storage_screens(bool media_saved)
{
    return send_display_task([this, media_saved] {
        if (media_saved) {
            if (screen_album_) screen_album_->on_media_saved();
            return;
        }
        if (screen_files_) screen_files_->on_storage_changed();
        if (screen_album_) screen_album_->on_storage_changed();
    });
}

bool Display::send_storage_task(esp_brookesia::lib_utils::TaskScheduler::OnceTask &&task)
{
    return task_scheduler_ && task_scheduler_->post(std::move(task), nullptr, STORAGE_TASK_GROUP);
}

bool Display::send_display_task(esp_brookesia::lib_utils::TaskScheduler::OnceTask &&task)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_NULL_RETURN(task_scheduler_, false, "Task scheduler is null");

    auto result = task_scheduler_->post(std::move(task), nullptr, Display::TASK_GROUP_NAME);
    BROOKESIA_CHECK_FALSE_RETURN(result, false, "Failed to post task function");

    return true;
}

bool Display::post_backend_task(esp_brookesia::lib_utils::TaskScheduler::OnceTask &&task)
{
    return task_scheduler_ && task_scheduler_->post(std::move(task));
}

void Display::open_binding_or_update(bool binding)
{
    if (!screen_settings_) return;
    if (!binding) {
        std::string active, error;
        open_app("settings", active, error, false, [this] {
            screen_settings_->open_binding_or_update(false, true);
        });
        return;
    }
    const auto current = current_screen_name();
    if (current != "Emote" && current != "Settings" && current != "Notifications" &&
        current != "Launcher" && current != "ControlCenter") return;
    screen_settings_->open_binding_or_update(binding, current == "Settings");
    if (current != "Settings") trigger_ui_action("OpenSettings");
}

bool Display::request_lan_pairing_prompt()
{
    if (!screen_settings_ || booting() || watch_intercom::overlay_visible() ||
        WifiProvisioning::get_instance().setup_open()) return false;
    return send_display_task([this] {
        if (!watch_intercom::overlay_visible() && !WifiProvisioning::get_instance().setup_open()) {
            screen_settings_->show_lan_pairing(true);
        }
    });
}

void Display::force_lvgl_overlay(bool enable)
{
    if (enable) {
        set_active_source_role(DrawSource::Lvgl, []() {
            if (lv_obj_t *top = lv_layer_top()) {
                lv_obj_invalidate(top);
            }
            if (auto *disp = LvglDisplaySource::get_instance().display()) {
                if (auto *refresh = lv_display_get_refr_timer(disp)) lv_timer_ready(refresh);
            }
        });
    } else if (ui_state_machine_ &&
               ui_state_machine_->get_current_state() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
        set_active_source_role(DrawSource::Emote);
    }
}

Display::TimerSnapshot Display::timer_snapshot() const
{
    TimerSnapshot out{};
    if (!screen_timer_ || esp_lv_adapter_lock(100) != ESP_OK) return out;
    lib_utils::FunctionGuard unlock_guard([]() { esp_lv_adapter_unlock(); });
    const auto ts = screen_timer_->snapshot();
    out.is_countdown = ts.is_countdown;
    out.is_pomodoro = ts.is_pomodoro;
    out.is_break = ts.is_break;
    out.round = ts.round;
    out.running = ts.running;
    out.finished = ts.finished;
    out.remaining_ms = ts.remaining_ms;
    out.target_ms = ts.target_ms;
    return out;
}

bool Display::control_timer(const std::string &action, uint32_t seconds)
{
    if (!screen_timer_) return false;
    if (action != "start" && action != "pomodoro" && action != "pomodoro_break") {
        return send_display_task([this, action, seconds] { screen_timer_->control(action, seconds); });
    }
    std::string active, error;
    return open_app("timer", active, error, true,
        [this, action, seconds] { screen_timer_->control(action, seconds); });
}

std::string Display::current_screen_name() const
{
    return ui_state_machine_ ? ui_state_machine_->get_current_state() : std::string{};
}

void Display::show_camera_status(const std::string &text, uint32_t auto_hide_ms)
{
    auto cam = screen_camera_;
    if (!cam) {
        return;
    }
    send_display_task([cam, text, auto_hide_ms]() {
        cam->show_status(text.empty() ? nullptr : text.c_str(), auto_hide_ms);
    });
}

bool Display::open_app(const std::string &raw_app_id, std::string &active_app, std::string &error, bool keep_agent_awake,
                       std::function<void()> on_open)
{
    if (!ui_state_machine_ || !task_scheduler_) {
        error = "显示服务未就绪";
        return false;
    }

    std::string key;
    key.reserve(raw_app_id.size());
    for (unsigned char c : raw_app_id) {
        if (c == ' ' || c == '-' || c == '_') continue;
        key.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c));
    }

    DisplayScreen target = DisplayScreen::Max;
    DisplayAction open_action = DisplayAction::Max;
    std::string canonical;

    if (key == "emote" || key == "home" || key == "表情" || key == "主页") {
        target = DisplayScreen::Emote;
        open_action = DisplayAction::BackToEmote;
        canonical = "emote";
    } else if (key == "launcher" || key == "apps" || key == "桌面" || key == "应用") {
        target = DisplayScreen::Launcher;
        open_action = DisplayAction::ScrollLeft;
        canonical = "launcher";
    } else if (key == "controlcenter" || key == "cc" || key == "控制中心") {
        target = DisplayScreen::ControlCenter;
        open_action = DisplayAction::OpenControlCenter;
        canonical = "control_center";
    } else if (key == "notifications" || key == "notification" || key == "notify" || key == "通知" || key == "通知中心") {
        target = DisplayScreen::Notifications;
        open_action = DisplayAction::OpenNotifications;
        canonical = "notifications";
    } else if (key == "minusone" || key == "minus1" || key == "widgets" || key == "负一屏" || key == "负1屏" || key == "小组件") {
        target = DisplayScreen::MinusOne;
        open_action = DisplayAction::OpenMinusOne;
        canonical = "minus_one";
    } else if (key == "alarm" || key == "alarms" || key == "闹钟") {
        target = DisplayScreen::Alarm;
        open_action = DisplayAction::OpenAlarm;
        canonical = "alarm";
    } else if (key == "weather" || key == "天气") {
        target = DisplayScreen::Weather;
        open_action = DisplayAction::OpenWeather;
        canonical = "weather";
    } else if (key == "music" || key == "音乐" || key == "播放器") {
        target = DisplayScreen::Music;
        open_action = DisplayAction::OpenMusic;
        canonical = "music";
    } else if (key == "netease" || key == "cloudmusic" || key == "网易云" || key == "网易云音乐") {
        target = DisplayScreen::Netease;
        open_action = DisplayAction::OpenNetease;
        canonical = "netease";
    } else if (key == "album" || key == "gallery" || key == "photos" || key == "相册") {
        target = DisplayScreen::Album;
        open_action = DisplayAction::OpenAlbum;
        canonical = "album";
    } else if (key == "camera" || key == "cam" || key == "相机" || key == "摄像头") {
        target = DisplayScreen::Camera;
        open_action = DisplayAction::OpenCamera;
        canonical = "camera";
    } else if (key == "files" || key == "file" || key == "文件" || key == "文件管理") {
        target = DisplayScreen::Files;
        open_action = DisplayAction::OpenFiles;
        canonical = "files";
    } else if (key == "timer" || key == "stopwatch" || key == "pomodoro" || key == "计时" || key == "计时器" ||
               key == "倒计时" || key == "番茄钟" || key == "番茄") {
        target = DisplayScreen::Timer;
        open_action = DisplayAction::OpenTimer;
        canonical = "timer";
    } else if (key == "game" || key == "2048" || key == "游戏") {
        target = DisplayScreen::Game;
        open_action = DisplayAction::OpenGame;
        canonical = "game";
    } else if (key == "memo" || key == "note" || key == "notes" || key == "便签" || key == "备忘" || key == "备忘录" || key == "语音便签") {
        target = DisplayScreen::Memo;
        open_action = DisplayAction::OpenMemo;
        canonical = "memo";
    } else if (key == "woodfish" || key == "muyu" || key == "木鱼" || key == "电子木鱼") {
        target = DisplayScreen::Woodfish;
        open_action = DisplayAction::OpenWoodfish;
        canonical = "woodfish";
    } else if (key == "settings" || key == "setting" || key == "设置") {
        target = DisplayScreen::Settings;
        open_action = DisplayAction::OpenSettings;
        canonical = "settings";
    } else if (key == "wifi" || key == "wlan" || key == "网络" || key == "无线网络") {
        target = DisplayScreen::WifiList;
        open_action = DisplayAction::OpenWifiList;
        canonical = "wifi";
    } else if (key == "about" || key == "硬件" || key == "关于") {
        target = DisplayScreen::About;
        open_action = DisplayAction::OpenAbout;
        canonical = "about";
    } else {
        error = "不支持的应用名称，可选: emote, launcher, control_center, notifications, minus_one, alarm, weather, music, album, camera, files, timer, memo, woodfish, game, settings, wifi, about";
        return false;
    }

    const std::string target_state = BROOKESIA_DESCRIBE_TO_STR(target);
    const std::string cur = ui_state_machine_->get_current_state();
    if (cur == target_state && !on_open) {
        active_app = canonical;
        return true;
    }

    const bool posted = send_display_task([this, target, target_state, open_action, keep_agent_awake, on_open = std::move(on_open)]() {
        static const std::string kEmote = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
        static const std::string kLauncher = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Launcher);
        static const std::string kCC = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::ControlCenter);
        static const std::string kNotif = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications);
        static const std::string kMinus = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne);
        static const std::string kSettings = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings);
        static const std::string kWifi = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Wifi);
        static const std::string kWifiList = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::WifiList);
        static const std::string kCamera = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera);
        static const std::string kAlbum = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album);

        auto trigger_with_policy = [this, keep_agent_awake, inline_transition = bool(on_open)](DisplayAction act) {
            if (keep_agent_awake) {
                suppress_next_agent_sleep_.store(true, std::memory_order_release);
            }
            (void)ui_state_machine_->trigger_action(BROOKESIA_DESCRIBE_TO_STR(act), inline_transition || keep_agent_awake);
            if (keep_agent_awake) {
                suppress_next_agent_sleep_.store(false, std::memory_order_release);
            }
        };

        std::string st = ui_state_machine_->get_current_state();
        if (st == target_state) {
            if (on_open) on_open();
            return;
        }

        // A programmatic route supersedes the gesture. The destination must
        // not inherit the old panel's offset or wait for its release.
        if (follow_active_.exchange(false, std::memory_order_acq_rel)) {
            follow_mode_.store(0, std::memory_order_release);
            follow_offset_.store(0, std::memory_order_release);
            follow_settling_ = false;
            follow_settling_since_us_ = 0;
            gesture_consumed_ = true;
            cancel_pointer_press();
        }

        if (target == DisplayScreen::Emote && !keep_agent_awake && !is_follow_drag() && !follow_settling_) {
            if (st == kLauncher || st == kCC || st == kNotif || st == kMinus) {
                follow_settling_ = true;
                if (st == kLauncher) {
                    screen_launcher_->settle_drag(true, true);
                } else if (st == kCC) {
                    screen_control_center_->settle_drag(true, true);
                } else if (st == kNotif) {
                    screen_notifications_->settle_drag(true, true);
                } else {
                    screen_minus_one_->settle_drag(true, true);
                }
                return;
            }
        }

        /* Direct single-hop Camera -> Emote return without flashing Launcher. */
        if (st == kCamera && target == DisplayScreen::Emote) {
            trigger_with_policy(DisplayAction::BackToEmote);
            return;
        }

        /* Normalize sub-screens back to Emote or Launcher via legal transitions,
           tracking the queued target state deterministically because trigger_action
           executes asynchronously on the Display task group. */
        if (st == kWifi) {
            trigger_with_policy(DisplayAction::ScrollRight);
            st = kWifiList;
        }
        if (st == kWifiList && target != DisplayScreen::WifiList) {
            trigger_with_policy(DisplayAction::BackToEmote);
            st = kEmote;
        }
        if (st == kSettings && target != DisplayScreen::Settings && target != DisplayScreen::WifiList) {
            trigger_with_policy(DisplayAction::BackToEmote);
            st = kEmote;
        }
        // Keep the notification caller for callbacks such as lyrics and OTA.
        const bool from_notification = st == kNotif &&
            (target == DisplayScreen::Music || target == DisplayScreen::Netease ||
             target == DisplayScreen::Settings || target == DisplayScreen::WifiList ||
             target == DisplayScreen::Alarm || target == DisplayScreen::Timer || target == DisplayScreen::Memo);
        if ((st == kCC && target != DisplayScreen::ControlCenter && target != DisplayScreen::Settings &&
             target != DisplayScreen::Alarm && target != DisplayScreen::Weather && target != DisplayScreen::WifiList) ||
            (st == kNotif && target != DisplayScreen::Notifications && !from_notification) ||
            (st == kMinus && target != DisplayScreen::MinusOne && target != DisplayScreen::Music &&
             target != DisplayScreen::Alarm && target != DisplayScreen::Timer && target != DisplayScreen::Memo &&
             target != DisplayScreen::Weather)) {
            trigger_with_policy(DisplayAction::BackToEmote);
            st = kEmote;
        }
        if (st == kAlbum && target != DisplayScreen::Album) {
            trigger_with_policy(DisplayAction::BackToLauncher);
            st = kLauncher;
        }
        if (st == kCamera && target != DisplayScreen::Camera && target != DisplayScreen::Album) {
            trigger_with_policy(DisplayAction::BackToEmote);
            st = kEmote;
        }
        static const std::string kAlarm = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Alarm);
        static const std::string kWeather = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Weather);
        static const std::string kMusic = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music);
        static const std::string kTimer = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Timer);
        static const std::string kMemo = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo);
        static const std::string kWoodfish = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish);
        static const std::string kNetease = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease);
        if ((st == kAlarm || st == kWeather || st == kMusic || st == kNetease || st == kTimer || st == kMemo || st == kWoodfish) &&
            st != target_state) {
            trigger_with_policy(DisplayAction::BackToEmote);
            st = kEmote;
        }
        if (st != kEmote && st != kLauncher && st != target_state &&
                !(st == kSettings && target == DisplayScreen::WifiList) &&
                !(st == kCC && (target == DisplayScreen::Settings || target == DisplayScreen::Alarm ||
                                target == DisplayScreen::Weather || target == DisplayScreen::WifiList)) &&
                !from_notification &&
                !(st == kMinus && (target == DisplayScreen::Music || target == DisplayScreen::Alarm ||
                                   target == DisplayScreen::Timer || target == DisplayScreen::Memo ||
                                   target == DisplayScreen::Weather))) {
            trigger_with_policy(DisplayAction::BackToLauncher);
            st = kLauncher;
        }

        if (st == target_state) return;

        if ((target == DisplayScreen::Emote || target == DisplayScreen::ControlCenter ||
             target == DisplayScreen::Notifications || target == DisplayScreen::MinusOne) && st == kLauncher) {
            trigger_with_policy(DisplayAction::BackToEmote);
            st = kEmote;
        }

        if (st != target_state) {
            trigger_with_policy(open_action);
        }
        if (on_open && ui_state_machine_->get_current_state() == target_state) on_open();
    });
    if (!posted) {
        error = "界面切换任务提交失败";
        return false;
    }
    active_app = canonical;
    return true;
}

bool Display::run_netease(std::function<void(ScreenNetease &)> action)
{
    std::string active, error;
    return open_app("netease", active, error, false, [this, action = std::move(action)] {
        if (screen_netease_) action(*screen_netease_);
    });
}

bool Display::strike_woodfish()
{
    std::string active, error;
    return open_app("woodfish", active, error, false, [this] {
        if (screen_woodfish_) screen_woodfish_->voice_strike();
    });
}

void Display::show_music_player(bool bluetooth)
{
    std::string active, error;
    open_app("music", active, error, false, [this, bluetooth] {
        screen_music_->show_player(bluetooth);
    });
}

bool Display::show_captured_photo(std::shared_ptr<uint16_t> pixels)
{
    return send_display_task([this, pixels = std::move(pixels)] { screen_camera_->show_captured_photo(pixels.get()); });
}

void Display::show_music_search(std::string query, const media::TrackItem *track, std::string error)
{
    std::string active, open_error;
    std::optional<media::TrackItem> result;
    if (track) result = *track;
    open_app("music", active, open_error, true,
             [this, query = std::move(query), result = std::move(result), error = std::move(error)]() {
        screen_music_->show_voice_search(query, result ? &*result : nullptr, error);
    });
}

void Display::open_notifications_for_alert()
{
    std::string active, err;
    (void)open_app("notifications", active, err, false);
    if (auto notif = screen_notifications_) {
        send_display_task([notif]() {
            notif->on_incoming_cloud_alert();
        });
    }
}
