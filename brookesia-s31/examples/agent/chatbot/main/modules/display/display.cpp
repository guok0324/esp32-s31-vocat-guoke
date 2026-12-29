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
#include "modules/display/ui/charge_label.hpp"
#include "modules/power/battery.hpp"
#include "modules/display/vocat_ppa_accel.hpp"
#include "private/utils.hpp"
#include "brookesia/lib_utils.hpp"
#include "brookesia/service_helper.hpp"
#include "brookesia/service_display/service_display.hpp"
#include "brookesia/expression_emote.hpp"
#include "brookesia/expression_emote/island.hpp"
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
#include "screens/doodle_mail.hpp"
#include "screens/files.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/cloud/cloud_client.hpp"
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
bool ai_agents_page_allows_conversation(const std::string &screen_name);
void ai_agents_sleep_after_navigation();
bool ai_agents_conversation_active();
bool ai_agents_boot_ready();
static void cancel_voice_launch();
bool ai_agents_is_speaking();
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
    boot_finished_us_ = esp_timer_get_time();
    last_activity_us_.store(boot_finished_us_, std::memory_order_release);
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
    // Keep the internal DMA allocation independent of the LVGL render tile.
    // One staging strip lasts across source changes and LVGL re-registration.
    constexpr size_t kStripBytes = 360 * 24 * sizeof(uint16_t);
    static auto *const strip = static_cast<uint8_t *>(heap_caps_aligned_alloc(
        64, kStripBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    config.stack_in_psram = false;
    config.require_double_buffer = true;
    config.use_psram = strip != nullptr;
    // Even a full-screen animation now finishes drawing before its first
    // strip reaches the panel. LVGL still renders only the dirty rectangle.
    // Retain smaller tiles on fragmented external heaps.
    constexpr size_t kRenderRows = 360;
    constexpr size_t kRenderBuffers = 2 * 360 * kRenderRows * sizeof(uint16_t);
    const auto external_block = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    config.buffer_height = strip ? (external_block >= kRenderBuffers + 1024 * 1024 ? kRenderRows : 72) : 12;
    ESP_LOGI("UI_PERF", "LVGL render rows=%u external=%d", unsigned(config.buffer_height), int(config.use_psram));
    // Only the small DMA buffer is in SRAM. Keep CPU-side transfers off
    // the LVGL render core and retain the synchronous handover/boot path.
    config.spi_transfer_core = strip ? 0 : -1;
    config.spi_staging = strip;
    config.spi_staging_bytes = strip ? kStripBytes : 0;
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
            const auto ppa = vocat_ppa_accel::take_stats();
            ESP_LOGI("UI_PERF", "lvgl_fps=%.1f frames=%lu window=%.0fms avg=%.2fms (draw=%.2f flush_cb=%.2f wait=%.2f strips/f=%.1f pixels/f=%.0f) max=%.2fms lvgl_gap p50/p95/p99=%.2f/%.2f/%.2fms >33ms=%lu >50ms=%lu ppa=%lu/%lu(%.2fms fb=%lu)",
                     frames * 1000000.0 / elapsed_us, static_cast<unsigned long>(p.frames), elapsed_us / 1000.0, avg_ms,
                     std::max(0.0, avg_ms - flush_ms - wait_ms), flush_ms, wait_ms, p.strips / frames, p.total_pixels / frames,
                     p.max_frame_us / 1000.0, percentile_ms(50), percentile_ms(95), percentile_ms(99),
                     static_cast<unsigned long>(p.long_intervals), static_cast<unsigned long>(p.over_50ms),
                     static_cast<unsigned long>(ppa.fills), static_cast<unsigned long>(ppa.blends),
                     ppa.hw_us / 1000.0, static_cast<unsigned long>(ppa.fallbacks));
            if (elapsed_us >= 850000 && p.frames >= 10 && p.total_pixels / p.frames >= 45000) {
                constexpr auto caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
                ESP_LOGI("UI_PERF", "scroll_sram free=%u largest=%u min=%u",
                         (unsigned)heap_caps_get_free_size(caps), (unsigned)heap_caps_get_largest_free_block(caps),
                         (unsigned)heap_caps_get_minimum_free_size(caps));
            }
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
    vocat_ppa_accel::install(disp);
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
            if (!watch_intercom::foreground_call() && !watch_intercom::monitor_page_visible()) {
                auto *d = static_cast<lv_display_t *>(lv_event_get_target(e));
                if (self.screen_launcher_) {
                    self.screen_launcher_->cache_app_frame(d, *area);
                }
                const bool scrolling = self.is_scroll_or_drag_active();
                if (self.screen_launcher_) self.screen_launcher_->mirror_live_flush(d, *area, scrolling);
                if (self.screen_control_center_) self.screen_control_center_->mirror_live_flush(d, *area, scrolling);
                if (self.screen_notifications_) self.screen_notifications_->mirror_live_flush(d, *area, scrolling);
                if (self.screen_minus_one_) self.screen_minus_one_->mirror_live_flush(d, *area, scrolling);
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
                BROOKESIA_LOGI("Installed responsive input guard (125Hz indev, scroll_limit=8, throw=10)");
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

bool Display::is_scroll_or_drag_active() const
{
    if (is_follow_drag() || follow_settling_) {
        return true;
    }
    if (pointer_indev_ != nullptr && lv_indev_get_scroll_obj(pointer_indev_) != nullptr) {
        return true;
    }
    return (esp_timer_get_time() - last_scroll_us_.load(std::memory_order_acquire)) < 200000;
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
    if (pressed && self.screen_sleeping_.load(std::memory_order_acquire)) {
        self.wake_swallow_until_us_.store(esp_timer_get_time() + 300000LL, std::memory_order_release);
        self.wake_screen("touch");
        self.wait_indev_release_ = true;
        self.lock_input_for_ms(260);
        self.pointer_pressed_ = false;
        self.press_braked_scroll_ = false;
        self.press_from_lock_ = false;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    if (pressed) {
        self.note_activity();
    }
    if (self.wait_indev_release_) {
        self.wait_indev_release_ = pressed;
        self.pointer_pressed_ = false;
        self.press_braked_scroll_ = false;
        self.press_from_lock_ = false;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    if (self.is_input_locked() || self.is_follow_drag() || self.follow_settling_ ||
        self.reveal_waiting_ || self.reveal_commit_timer_) {
        /* Only swallow while the transient lock/animation is actually active; do NOT
         * latch wait_indev_release_, otherwise a swipe started 10ms before unlock gets
         * silently dropped for the entire gesture! */
        self.press_from_lock_ = pressed;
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
        /* A finger already held across a lock boundary may drag/scroll immediately,
         * but must not fire an accidental tap on release. */
        self.pointer_moved_ = self.press_braked_scroll_ || std::exchange(self.press_from_lock_, false);
    } else if (!pressed) {
        self.press_from_lock_ = false;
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
    if (source == DrawSource::Emote || source == DrawSource::Video) {
        sleep_revoked_emote_.store(false, std::memory_order_release);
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

    // The expression renderer owns a different source. A screen-enter
    // callback only queues that handoff. Keep the last frozen frame above
    // the departing app until the service actually grants ownership.
    if (source == DrawSource::Emote && !on_ready) {
        on_ready = [this]() {
            if (reveal_overlay_ && island_sheet_ && !island_opening_ &&
                current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
                lv_obj_delete(reveal_overlay_);
            }
        };
    } else if (source == DrawSource::Lvgl && !on_ready) {
        // Ensure a full-screen repaint once Display service actually grants LVGL ownership
        // (prevents stale Emote pixels from remaining in LCD GRAM behind partial LVGL updates).
        on_ready = []() {
            if (auto *scr = lv_screen_active()) {
                lv_obj_invalidate(scr);
                if (auto *disp = lv_obj_get_display(scr)) {
                    if (auto *refresh = lv_display_get_refr_timer(disp)) {
                        lv_timer_ready(refresh);
                    }
                }
            }
        };
    }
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
                    cancel_voice_launch();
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

extern "C" void vocat_set_ui20_runtime_fallback(const lv_font_t *runtime_font);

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
            // The renderer uses mapped assets. Preserve internal heap for Bluetooth and audio.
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
            // A timed island update may load an icon from gfx_render. A direct
            // partition read disables the cache and cannot run on its PSRAM stack.
            .flag_enable_mmap = true,
        };
        auto result = EmoteHelper::call_function_sync(
                          EmoteHelper::FunctionId::LoadAssetsSource, BROOKESIA_DESCRIBE_TO_JSON(source).as_object(),
                          service::helper::Timeout(LOAD_ASSETS_TIMEOUT_MS)
                      );
        BROOKESIA_CHECK_FALSE_RETURN(result.has_value(), false, "Failed to load emote assets: %1%", result.error());
    }
    {
        auto &emote = expression::Emote::get_instance();
        emote.set_before_assets_release_callback([]() {
            const bool locked = (esp_lv_adapter_lock(100) == ESP_OK);
            vocat_set_ui20_runtime_fallback(nullptr);
            if (locked) esp_lv_adapter_unlock();
        });
        if (const auto *emote_font = static_cast<const lv_font_t *>(emote.text_font())) {
            const bool locked = (esp_lv_adapter_lock(100) == ESP_OK);
            vocat_set_ui20_runtime_fallback(emote_font);
            if (locked) esp_lv_adapter_unlock();
        }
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
extern void ai_agents_next_island_item();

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
    if (screen_sleeping_.load(std::memory_order_acquire)) {
        if (info.event_type == GestureEventType::Press) {
            wake_swallow_until_us_.store(esp_timer_get_time() + 300000LL, std::memory_order_release);
            wake_screen("gesture");
            wait_indev_release_ = true;
            lock_input_for_ms(260);
            gesture_locked_at_press_ = true;
        }
        gesture_consumed_ = true;
        return;
    }
    if (info.event_type == GestureEventType::Press) {
        note_activity();
        if (esp_timer_get_time() < wake_swallow_until_us_.load(std::memory_order_acquire)) {
            gesture_consumed_ = true;
            gesture_locked_at_press_ = true;
            return;
        }
    }
    heal_stale_follow_settling();
    // The envelope owns LVGL input. Suppress raw navigation through release,
    // including a queued press that predates dismissal on the LVGL thread.
    if (screen_doodle_ && screen_doodle_->owns_incoming_gesture(gesture_sample_us_)) {
        gesture_consumed_ = true;
        return;
    }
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
        // Consume taps made on a pending announcement so the same release
        // cannot accidentally open the clock/settings hiding underneath it.
        const bool pending = expression::island::launch_ticket.load() != 0;
        const bool locked = is_input_locked() || reveal_overlay_;
        if (pending && !locked) cancel_voice_launch();
        gesture_moved_ = false;
        gesture_locked_at_press_ = locked || pending;
        // Only consume immediately if an active drag/settle owns the touch; a swipe
        // that begins right before a brief input lock expires will work once unlocked.
        gesture_consumed_ = is_follow_drag() || follow_settling_;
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
        } else if (!gesture_consumed_ && !gesture_moved_ && !gesture_locked_at_press_ &&
                   !is_input_locked() && !follow_settling_ && info.flags_short_duration) {
            const auto current = ui_state_machine_->get_current_state();
            if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications) &&
                is_click_allowed() && screen_notifications_->can_tap_to_close(info.start_x, info.start_y)) {
                std::string active, error;
                open_app("emote", active, error, false);
            } else if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
                namespace island = esp_brookesia::expression::island;
                using island::Item;
                const auto frame = island::visible.load();
                const auto pair = island::Pair::from(frame);
                const int half = frame >> 16;
                const bool hit = info.start_x >= 180 - half && info.start_x < 180 + half &&
                                 info.start_y >= island::center_y - 28 && info.start_y < island::center_y + 28;
                if (hit && pair.other != Item::Clock && half >= island::activity_half - 2 &&
                    info.start_x >= 180 + half - island::secondary_target) {
                    ai_agents_next_island_item();
                } else if (hit && pair.primary == Item::Power) {
                    reveal_island(DisplayAction::OpenControlCenter);
                } else if (hit && pair.primary == Item::Monitor) {
                    watch_intercom::show_monitor_page();
                } else if (hit && pair.primary == Item::Notice) {
                    reveal_island(DisplayAction::OpenNotifications);
                } else if (hit && pair.primary == Item::Network) {
                    reveal_island(DisplayAction::OpenWifiList);
                } else if (hit && pair.primary == Item::Timer) {
                    reveal_island(DisplayAction::OpenTimer);
                } else if (hit && pair.primary != Item::Music && screen_settings_) {
                    if (pair.primary == Item::Binding || pair.primary == Item::Voice)
                        screen_settings_->open_binding_or_update(true, false);
                    else if (pair.primary == Item::Update)
                        screen_settings_->open_binding_or_update(false, false);
                    else
                        screen_settings_->request_status_page();
                    reveal_island(DisplayAction::OpenSettings);
                } else if (pair.primary == Item::Music || (!hit && ai_agents_is_any_music_playing())) {
                    const auto music = media::MusicSession::get_instance().snapshot(false);
                    const bool netease = music.source == media::MusicSource::Netease ||
                        (music.source == media::MusicSource::None &&
                         watch_config::get().default_music_app == watch_config::MusicApp::Netease);
                    reveal_island(netease ? DisplayAction::OpenNetease : DisplayAction::OpenMusic);
                } else {
                    const auto ts = timer_snapshot();
                    if ((ts.is_countdown || ts.is_pomodoro) && ts.running && ts.remaining_ms > 0)
                        reveal_island(DisplayAction::OpenTimer);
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
    std::shared_ptr<ScreenStopwatch> screen_stopwatch;
    std::shared_ptr<ScreenTimer> screen_timer;
    std::shared_ptr<ScreenGame> screen_game;
    std::shared_ptr<ScreenMemo> screen_memo;
    std::shared_ptr<ScreenWoodfish> screen_woodfish;
    std::shared_ptr<ScreenNetease> screen_netease;
    std::shared_ptr<ScreenDoodleMail> screen_doodle;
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
            screen_stopwatch = std::make_shared<ScreenStopwatch>(), false, "Failed to create state"
        );
        screen_stopwatch_ = screen_stopwatch;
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
            screen_doodle = std::make_shared<ScreenDoodleMail>(), false, "Failed to create state"
        );
        screen_doodle_ = screen_doodle;
        BROOKESIA_CHECK_EXCEPTION_RETURN(
            screen_about = std::make_shared<ScreenAbout>(), false, "Failed to create state"
        );
        screen_about_ = screen_about;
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
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_stopwatch), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_timer), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_game), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_memo), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_woodfish), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_netease), false, "Failed to add state");
    BROOKESIA_CHECK_FALSE_RETURN(ui_state_machine_->add_state(screen_doodle), false, "Failed to add state");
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
    auto action_open_stopwatch = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenStopwatch);
    auto action_open_timer = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenTimer);
    auto action_open_game = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenGame);
    auto action_open_memo = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMemo);
    auto action_open_woodfish = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWoodfish);
    auto action_open_netease = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenNetease);
    auto action_open_doodle = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenDoodleMail);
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
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_stopwatch, screen_stopwatch->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_timer, screen_timer->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_game, screen_game->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_memo, screen_memo->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_woodfish, screen_woodfish->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_netease, screen_netease->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_emote->get_name(), action_open_doodle, screen_doodle->get_name()), false, "Failed to add transition");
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
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_stopwatch, screen_stopwatch->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_timer, screen_timer->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_memo, screen_memo->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_notifications->get_name(), action_open_doodle, screen_doodle->get_name()), false, "Failed to add transition");

    /* MinusOne transitions (slides right from left; dismiss leftward OR via intuitive left-edge right swipe) */
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_scroll_left, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_edge_scroll_left, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_alarm, screen_alarm->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_music, screen_music->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_netease, screen_netease->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_minus_one->get_name(), action_open_stopwatch, screen_stopwatch->get_name()), false, "Failed to add transition");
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
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_netease->get_name(), action_back_to_minus_one, screen_minus_one->get_name()), false, "Failed to add transition");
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
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_files->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_launcher->get_name(), action_open_stopwatch, screen_stopwatch->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_stopwatch->get_name(), action_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_stopwatch->get_name(), action_edge_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_stopwatch->get_name(), action_back_to_launcher, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_stopwatch->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_stopwatch->get_name(), action_back_to_minus_one, screen_minus_one->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_stopwatch->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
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
            screen_game->get_name(), action_scroll_right, screen_launcher->get_name()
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
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_game->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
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
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_launcher->get_name(), action_open_doodle, screen_doodle->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_doodle->get_name(), action_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_doodle->get_name(), action_edge_scroll_right, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_doodle->get_name(), action_back_to_launcher, screen_launcher->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_doodle->get_name(), action_back_to_notifications, screen_notifications->get_name()), false, "Failed to add transition");
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_doodle->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");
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
    BROOKESIA_CHECK_FALSE_RETURN(add_tr(screen_about->get_name(), action_back_to_emote, screen_emote->get_name()), false, "Failed to add transition");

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
        if (from == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) cancel_voice_launch();
        // Programmatic navigation must not leave a hidden modal intercepting input.
        if (screen_doodle_ && screen_doodle_->incoming_visible()) screen_doodle_->hide_incoming_overlay(false);
        // A page may still run its on_open callback (lyrics, update details)
        // under this LVGL lock. Present after that callback, never between
        // loading the root and selecting the requested child.
        const bool entering_emote = to == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
        const bool page_reveal = reveal_overlay_ && reveal_waiting_ && !island_sheet_;
        const bool awaiting_emote = island_sheet_ && !island_opening_ && entering_emote;
        if (reveal_overlay_ && !awaiting_emote) {
            const bool island_reveal = island_sheet_ && island_opening_ && reveal_waiting_ &&
                from == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) &&
                action == BROOKESIA_DESCRIBE_TO_STR(island_app_);
            if ((page_reveal || island_reveal) && !entering_emote && !watch_intercom::overlay_visible()) {
                reveal_waiting_ = false;
                reveal_commit_timer_ = lv_timer_create([](lv_timer_t *timer) {
                    auto &self = *static_cast<Display *>(lv_timer_get_user_data(timer));
                    self.reveal_commit_timer_ = nullptr;
                    self.commit_reveal();
                }, 1, this);
                if (reveal_commit_timer_) lv_timer_set_repeat_count(reveal_commit_timer_, 1);
                else commit_reveal();
            } else if (island_sheet_ || lv_obj_get_parent(reveal_overlay_) != lv_screen_active()) {
                lv_obj_delete(reveal_overlay_);
            }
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
        static const std::string kStopwatch = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Stopwatch);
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
        } else if (to == kStopwatch) {
            stopwatch_entry_screen_ = from;
        } else if (to == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo)) {
            memo_entry_screen_ = from;
        } else if (to == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail)) {
            doodle_entry_screen_ = from;
        }
        if (to == kEmote || (from == kEmote && island_app_ != DisplayAction::Max &&
                action != BROOKESIA_DESCRIBE_TO_STR(island_app_))) island_app_ = DisplayAction::Max;
        if (from == kNotifications || from == kMinusOne || from == kControlCenter) {
            notification_motion_caller_ = from;
            notification_motion_page_ = page_reveal ? to : "";
            if (page_reveal) notification_entry_origin_ = reveal_origin_;
        } else if (to == notification_motion_caller_ && notification_motion_page_ == from) {
            notification_motion_page_.clear();
            animate_caller_reveal(notification_entry_origin_, false, false, {});
        }

        note_activity();
        const bool is_emote = (to == kEmote);
        const bool allow_conv = ai_agents_page_allows_conversation(to);
        const bool keep_awake = suppress_next_agent_sleep_.exchange(false, std::memory_order_acq_rel);
        ai_agents_set_conversation_enabled(allow_conv || keep_awake);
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

    start_snapshot_bg_timer();
    return true;
}

void Display::notify_status_changed_for_snapshots()
{
    if (screen_launcher_) {
        screen_launcher_->refresh_header(true);
    }
}

void Display::start_snapshot_bg_timer()
{
    if (last_activity_us_.load(std::memory_order_acquire) == 0) {
        last_activity_us_.store(esp_timer_get_time(), std::memory_order_release);
    }
    if (!screen_sleep_timer_) {
        screen_sleep_timer_ = lv_timer_create([](lv_timer_t *t) {
            if (auto *self = static_cast<Display *>(lv_timer_get_user_data(t))) {
                self->check_auto_screen_sleep();
            }
        }, 1000, this);
    }
    if (snapshot_bg_timer_) return;
    if (!boot_splash_active_.load(std::memory_order_acquire) && boot_finished_us_ == 0) {
        boot_finished_us_ = esp_timer_get_time();
    }
    snapshot_bg_timer_ = lv_timer_create([](lv_timer_t *t) {
        auto *self = static_cast<Display *>(lv_timer_get_user_data(t));
        if (!self) return;
        if (self->boot_splash_active_.load(std::memory_order_acquire) ||
            self->boot_handoff_pending_.load(std::memory_order_acquire) ||
            self->is_interaction_busy() ||
            self->reveal_overlay_ != nullptr ||
            watch_intercom::overlay_visible() ||
            camera_capture::is_busy() ||
            ai_agents_conversation_active() ||
            ai_agents_is_speaking()) {
            return;
        }
        const int64_t now = esp_timer_get_time();
        if (self->boot_finished_us_ == 0 || (now - self->boot_finished_us_) < 1200000LL) {
            return;
        }
        if (self->current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
            return;
        }
        // Consume the most recent charge edge only on an actual, unobscured
        // face. The startup timeout also covers a deliberately offline watch.
        const auto battery_info = battery::get();
        const auto event = battery_info.valid ? battery_info.charge_notice : self->charge_notice_;
        if (event != self->charge_notice_) {
            if (!event) {
                expression::Emote::get_instance().offer_power_hint(nullptr);
                self->charge_notice_ = 0;
            } else if ((ai_agents_boot_ready() || now - self->boot_finished_us_ >= 12000000LL) &&
                       !watch_alarm::AlarmManager::get_instance().is_ringing() &&
                       !expression::island::launch_ticket.load() &&
                       !expression::island::blocks_charge(expression::island::Pair::from(expression::island::visible.load()))) {
                auto label = watch_ui::make_charge_label(font_ui_20, battery_info.percent, battery_info.full);
                if (label && expression::Emote::get_instance().offer_power_hint(std::move(label))) {
                    self->charge_notice_ = event;
                    ESP_LOGI("Island", "power=%s soc=%d%%", battery_info.full ? "full" : "charging",
                             battery_info.percent);
                    return;
                }
            }
        }
        // Stagger offscreen pre-warm & state-driven re-snapshots: at most 1 page per 500ms Emote-idle tick.
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint8_t slot = static_cast<uint8_t>((self->snapshot_poll_cursor_ + attempt) & 3u);
            bool captured = false;
            if (slot == 0 && self->screen_launcher_) {
                captured = self->screen_launcher_->poll_background_snapshot();
            } else if (slot == 1 && self->screen_control_center_) {
                captured = self->screen_control_center_->poll_background_snapshot();
            } else if (slot == 2 && self->screen_notifications_) {
                captured = self->screen_notifications_->poll_background_snapshot();
            } else if (slot == 3 && self->screen_minus_one_) {
                captured = self->screen_minus_one_->poll_background_snapshot();
            }
            if (captured) {
                self->snapshot_poll_cursor_ = static_cast<uint8_t>((slot + 1u) & 3u);
                ESP_LOGI("DialComp", "Background snapshot updated slot=%u", static_cast<unsigned>(slot));
                return;
            }
        }
        // P4: Once the 4 swipe snapshots are settled on idle Emote, stagger 1-time offscreen
        // layout + PSRAM FontCache glyph warm-up for high-frequency app screens (0 B SRAM).
        if (self->app_prewarm_cursor_ < 13u) {
            lv_obj_t *target_root = nullptr;
            switch (self->app_prewarm_cursor_) {
            case 0: target_root = self->screen_settings_ ? self->screen_settings_->root_obj() : nullptr; break;
            case 1: target_root = self->screen_netease_ ? self->screen_netease_->root_obj() : nullptr; break;
            case 2: target_root = self->screen_music_ ? self->screen_music_->root_obj() : nullptr; break;
            case 3: target_root = self->screen_weather_ ? self->screen_weather_->root_obj() : nullptr; break;
            case 4: target_root = self->screen_alarm_ ? self->screen_alarm_->root_obj() : nullptr; break;
            case 5: target_root = self->screen_stopwatch_ ? self->screen_stopwatch_->root_obj() : nullptr; break;
            case 6: target_root = self->screen_timer_ ? self->screen_timer_->root_obj() : nullptr; break;
            case 7: target_root = self->screen_memo_ ? self->screen_memo_->root_obj() : nullptr; break;
            case 8: target_root = self->screen_woodfish_ ? self->screen_woodfish_->root_obj() : nullptr; break;
            case 9: target_root = self->screen_files_ ? self->screen_files_->root_obj() : nullptr; break;
            case 10: target_root = self->screen_game_ ? self->screen_game_->root_obj() : nullptr; break;
            case 11: target_root = self->screen_doodle_ ? self->screen_doodle_->prewarm_root() : nullptr; break;
            case 12: target_root = self->screen_about_ ? self->screen_about_->root_obj() : nullptr; break;
            default: break;
            }
            bool done = true;
            if (target_root && target_root != lv_screen_active()) {
                done = watch_ui::prewarm_screen_layout_and_glyphs(
                    target_root, &self->app_prewarm_glyph_offset_, &self->app_prewarm_glyphs_, 18000LL);
            }
            if (done) {
                self->app_prewarm_glyph_offset_ = 0;
                ++self->app_prewarm_cursor_;
                if (self->app_prewarm_cursor_ == 13u) {
                    ESP_LOGI("UI_PREWARM", "Completed 13 app prewarm slots (%u glyph lookups)",
                             static_cast<unsigned>(self->app_prewarm_glyphs_));
                }
            }
        }
    }, 500, this);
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
    static const std::string kStopwatch = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Stopwatch);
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

    if (cur == kGame && screen_game_ != nullptr && screen_game_->wants_4way_swipe()) {
        if (action == kEdgeScrollRight) {
            if (screen_game_->can_handle_back_internally()) {
                return dispatch_local([this]() {
                    if (screen_game_ != nullptr) {
                        (void)screen_game_->handle_back();
                    }
                });
            }
            mapped_action = (island_app_ == DisplayAction::OpenGame)
                ? BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote)
                : BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollRight);
        } else {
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
            if (dir >= 0) {
                return dispatch_local([this, dir]() {
                    if (screen_game_ != nullptr) {
                        screen_game_->move_dir(dir);
                    }
                });
            }
        }
    } else if (cur == kGame && screen_game_ != nullptr && screen_game_->wants_h_swipe() &&
               (action == kScrollLeft || action == kEdgeScrollLeft || action == kScrollRight)) {
        const int delta = (action == kScrollLeft || action == kEdgeScrollLeft) ? 1 : -1;
        if (screen_game_->can_handle_h_swipe(delta)) {
            return dispatch_local([this, delta]() {
                if (screen_game_ != nullptr) {
                    (void)screen_game_->handle_h_swipe(delta);
                }
            });
        }
        /* Not consumed (e.g. Wheel mode 0 or Hub card 0 swiping right) -> fall through to back/exit below */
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
        if (screen_timer_ != nullptr && screen_timer_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_timer_ != nullptr) {
                    screen_timer_->handle_back();
                }
            });
        }
        if (timer_entry_screen_ == kNotifications || timer_entry_screen_ == kMinusOne || timer_entry_screen_ == kEmote) {
            mapped_action = map_caller_back(timer_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
        }
    } else if (cur == kStopwatch && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (stopwatch_entry_screen_ == kNotifications || stopwatch_entry_screen_ == kMinusOne || stopwatch_entry_screen_ == kEmote) {
            mapped_action = map_caller_back(stopwatch_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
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
        if (island_app_ == DisplayAction::OpenWoodfish) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
        }
    } else if (cur == kFiles && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if ((screen_files_ != nullptr) && screen_files_->is_subview_open()) {
            return dispatch_local([this]() {
                if (screen_files_ != nullptr) {
                    screen_files_->handle_back();
                }
            });
        }
        if (island_app_ == DisplayAction::OpenFiles) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
        }
    } else if (cur == kGame && ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (screen_game_ != nullptr && screen_game_->can_handle_back_internally()) {
            return dispatch_local([this]() {
                if (screen_game_ != nullptr) {
                    (void)screen_game_->handle_back();
                }
            });
        }
        if (island_app_ == DisplayAction::OpenGame) {
            mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
        }
    } else if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail) &&
               ((action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (screen_doodle_ != nullptr && screen_doodle_->can_handle_back_internally()) {
            return dispatch_local([this]() {
                if (screen_doodle_ != nullptr) (void)screen_doodle_->handle_back();
            });
        }
        mapped_action = map_caller_back(doodle_entry_screen_, BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
    } else if (cur == kAbout && ((action == kScrollRight) || (action == kEdgeScrollRight)) &&
               island_app_ == DisplayAction::OpenAbout) {
        mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
    } else if (cur == kCamera && ((action == kScrollRight) || (action == kEdgeScrollRight)) &&
               island_app_ == DisplayAction::OpenCamera) {
        mapped_action = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote);
    } else if (cur == kAlbum && ((action == kScrollLeft) || (action == kScrollRight) || (action == kEdgeScrollRight))) {
        if (screen_album_ != nullptr && screen_album_->is_subview_open()) {
            const int delta = (action == kScrollLeft) ? 1 : -1;
            return dispatch_local([this, delta]() {
                if (screen_album_ != nullptr) {
                    screen_album_->navigate_media(delta);
                }
            });
        }
        if (action == kScrollLeft) {
            return true;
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
                (cur == kTimer) || (cur == kGame) || (cur == kAbout) || (cur == kAlarm) || (cur == kWeather) ||
                (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo)) ||
                (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish)) ||
                (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail)))) {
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
    static const std::string kOpenStopwatch = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenStopwatch);
    static const std::string kOpenTimer = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenTimer);
    static const std::string kOpenGame = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenGame);
    static const std::string kOpenMemo = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMemo);
    static const std::string kOpenWoodfish = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWoodfish);
    static const std::string kOpenNetease = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenNetease);
    static const std::string kOpenDoodle = BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenDoodleMail);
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
        (cur == kStopwatch && mapped_action == kOpenStopwatch) ||
        (cur == kTimer && mapped_action == kOpenTimer) ||
        (cur == kGame && mapped_action == kOpenGame) ||
        (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo) && mapped_action == kOpenMemo) ||
        (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish) && mapped_action == kOpenWoodfish) ||
        (cur == kNetease && mapped_action == kOpenNetease) ||
        (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail) && mapped_action == kOpenDoodle) ||
        (cur == kAbout && mapped_action == kOpenAbout) ||
        (cur == kLauncher && mapped_action == kBackToLauncher)) {
        return true;
    }

    auto open_action_for_state = [](const std::string &state) -> DisplayAction {
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Launcher)) return DisplayAction::ScrollLeft;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::ControlCenter)) return DisplayAction::OpenControlCenter;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne)) return DisplayAction::OpenMinusOne;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music)) return DisplayAction::OpenMusic;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease)) return DisplayAction::OpenNetease;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications)) return DisplayAction::OpenNotifications;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Stopwatch)) return DisplayAction::OpenStopwatch;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Timer)) return DisplayAction::OpenTimer;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::WifiList)) return DisplayAction::OpenWifiList;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings)) return DisplayAction::OpenSettings;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Alarm)) return DisplayAction::OpenAlarm;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Weather)) return DisplayAction::OpenWeather;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo)) return DisplayAction::OpenMemo;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish)) return DisplayAction::OpenWoodfish;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album)) return DisplayAction::OpenAlbum;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Files)) return DisplayAction::OpenFiles;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Game)) return DisplayAction::OpenGame;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail)) return DisplayAction::OpenDoodleMail;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::About)) return DisplayAction::OpenAbout;
        if (state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera)) return DisplayAction::OpenCamera;
        return DisplayAction::Max;
    };
    const DisplayAction cur_open_action = open_action_for_state(cur);
    const bool returning_to_island =
        (cur_open_action != DisplayAction::Max) && (island_app_ == cur_open_action);
    if (returning_to_island && mapped_action == kBackToLauncher) {
        mapped_action = kBackToEmote;
    }
    if (returning_to_island && mapped_action == kBackToEmote) {
        if (send_display_task([this, cur, mapped_action]() {
            if (current_screen_name() != cur || reveal_overlay_) return;
            island_app_ = DisplayAction::Max;
            auto go_back = [this, cur, mapped_action]() {
                if (current_screen_name() == cur) trigger_ui_action(mapped_action);
            };
            auto start_collapse = [this, cur, go_back]() {
                if (current_screen_name() != cur) return;
                if (!animate_caller_reveal(island_origin_, true, false, go_back)) go_back();
            };
            if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera)) {
                if (!set_active_source_role(DrawSource::Lvgl, start_collapse)) go_back();
            } else {
                start_collapse();
            }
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

void Display::reveal_island(DisplayAction action, bool programmatic, bool keep_agent_awake,
                            std::function<void()> on_open)
{
    const auto ticket = programmatic ? expression::island::launch_ticket.load() : 0u;
    auto finish = [this, action, ticket, keep_agent_awake, on_open = std::move(on_open)]() mutable {
        auto run_transition = [this, action, ticket, keep_agent_awake, on_open = std::move(on_open)]() mutable {
            static const std::string kEmote = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
            if (current_screen_name() != kEmote) return;
            if (ticket && (ticket != expression::island::launch_ticket.load() ||
                           watch_intercom::overlay_visible() || watch_alarm::AlarmManager::get_instance().is_ringing())) {
                expression::Emote::get_instance().dismiss_announcement(ticket);
                if (!watch_intercom::overlay_visible()) set_active_source_role(DrawSource::Emote);
                return;
            }
            island_app_ = action;
            if (keep_agent_awake) {
                suppress_next_agent_sleep_.store(true, std::memory_order_release);
            }
            const bool inline_tr = bool(on_open) || keep_agent_awake;
            const bool ok = ui_state_machine_->trigger_action(BROOKESIA_DESCRIBE_TO_STR(action), inline_tr);
            if (!ok) {
                if (keep_agent_awake) {
                    suppress_next_agent_sleep_.store(false, std::memory_order_release);
                }
                if (ticket) expression::Emote::get_instance().dismiss_announcement(ticket);
                island_app_ = DisplayAction::Max;
                if (!watch_intercom::overlay_visible()) set_active_source_role(DrawSource::Emote);
                return;
            }
            if (on_open) on_open();
        };
        if (!send_display_task(std::move(run_transition))) {
            if (ticket) expression::Emote::get_instance().dismiss_announcement(ticket);
            island_app_ = DisplayAction::Max;
            if (!watch_intercom::overlay_visible()) set_active_source_role(DrawSource::Emote);
        }
    };
    if (!programmatic && !is_click_allowed()) return;
    if (reveal_overlay_ || watch_intercom::foreground_call() || watch_intercom::monitor_page_visible()) {
        if (programmatic) finish();
        return;
    }
    namespace island = esp_brookesia::expression::island;
    const auto state = island::visible.load();
    const auto half = state ? int(state >> 16) : (programmatic ? island::activity_half : island::clock_half);
    const int radius = (state && island::Pair::from(state).primary == island::Item::Clock) ?
        island::clock_radius : island::activity_radius;
    island_origin_ = {180 - half, island::center_y - radius, 179 + half, island::center_y + radius - 1};
    const uint8_t *frame = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
    if (!brookesia_emote_get_frozen_frame(&frame, &w, &h) || !frame || !w || !h) {
        finish();
    } else if (!set_active_source_role(DrawSource::Lvgl, [this, finish]() mutable {
        if (current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) return;
        if (!animate_caller_reveal(island_origin_, true, true, finish)) finish();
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
    // The app unloads its root before the next screen is ready. Keep the
    // frozen frame independent of both pages until the transition commits.
    auto *overlay = reveal_overlay_ = lv_obj_create(use_emote ? lv_layer_top() : lv_screen_active());
    if (!overlay) return false;
    island_sheet_ = use_emote;
    island_opening_ = opening;
    if (use_emote) lv_obj_move_background(overlay);
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(overlay, [](lv_event_t *event) {
        auto &self = *static_cast<Display *>(lv_event_get_user_data(event));
        self.clear_reveal(static_cast<lv_obj_t *>(lv_event_get_target(event)));
    }, LV_EVENT_DELETE, this);
    if (frame) {
        island_frame_.header.magic = LV_IMAGE_HEADER_MAGIC;
        island_frame_.header.cf = LV_COLOR_FORMAT_RGB565;
        island_frame_.header.w = w;
        island_frame_.header.h = h;
        island_frame_.header.stride = w * 2;
        island_frame_.data_size = w * h * 2;
        island_frame_.data = frame;
        lv_image_cache_drop(&island_frame_);
        auto *backdrop = lv_image_create(overlay);
        if (!backdrop) {
            lv_obj_delete(overlay);
            return false;
        }
        lv_obj_set_pos(backdrop, 0, 0);
        lv_obj_set_size(backdrop, round_ui::kScreenSize, round_ui::kScreenSize);
        lv_obj_set_style_opa(backdrop, LV_OPA_COVER, 0);
        lv_obj_remove_flag(backdrop, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(backdrop, LV_OBJ_FLAG_SCROLLABLE);
        lv_image_set_src(backdrop, &island_frame_);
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
    const uint32_t duration = use_emote ? (opening ? 235 : 210) : 145;
    lock_input_for_ms(duration + 10);
    const bool started = watch_ui::animate_progress(disc, this, opening ? 0 : 256, opening ? 256 : 0, duration,
        [](lv_anim_t *anim, int32_t progress) {
            auto &self = *static_cast<Display *>(lv_anim_get_user_data(anim));
            auto *shape = static_cast<lv_obj_t *>(anim->var);
            if (self.island_sheet_) {
                watch_ui::position_card_reveal(shape, self.reveal_origin_,
                    esp_brookesia::expression::island::activity_radius, progress);
                lv_obj_set_style_bg_color(shape, lv_color_mix(lv_color_black(),
                    lv_color_hex(0x181c20), progress * 255 / 256), 0);
            } else {
                watch_ui::position_card_reveal(shape, self.reveal_origin_, 20, progress);
            }
        }, [](lv_anim_t *anim) {
            auto &self = *static_cast<Display *>(lv_anim_get_user_data(anim));
            auto done = std::move(self.reveal_open_);
            const bool active = self.island_sheet_ || lv_obj_get_parent(self.reveal_overlay_) == lv_screen_active();
            const bool navigate = active && done && !watch_intercom::foreground_call() &&
                                  !watch_intercom::monitor_page_visible();
            if (self.island_sheet_ && !self.island_opening_ && navigate) {
                // Finish on the held expression instead of a tiny black dot.
                lv_obj_add_flag(static_cast<lv_obj_t *>(anim->var), LV_OBJ_FLAG_HIDDEN);
            }
            // On success the state machine retires it. A slow task must not
            // expose the previous app for a frame. Keep a bounded failure path.
            self.reveal_waiting_ = navigate;
            retire_reveal_sheet(self.reveal_overlay_, navigate ? 1500 : 1);
            if (navigate) done();
        });
    if (!started) lv_obj_delete(overlay);
    return started;
}

void Display::clear_reveal(lv_obj_t *sheet)
{
    if (sheet != reveal_overlay_) return;
    if (reveal_commit_timer_) {
        lv_timer_delete(reveal_commit_timer_);
        reveal_commit_timer_ = nullptr;
    }
    reveal_overlay_ = nullptr;
    reveal_waiting_ = island_sheet_ = island_opening_ = false;
    reveal_open_ = {};
}

void Display::commit_reveal()
{
    if (!reveal_overlay_) return;
    if (watch_intercom::overlay_visible()) {
        lv_obj_delete(reveal_overlay_);
        return;
    }
    const auto start = esp_timer_get_time();
    auto &panel = esp_brookesia::service::Display::get_instance();
    const bool masked = panel.mask_first_frame(display_output_id_, true);
    bool complete = false;
    {
        lib_utils::FunctionGuard restore([this, &panel, masked]() {
            if (masked && !panel.mask_first_frame(display_output_id_, false))
                ESP_LOGE("Display", "Failed to restore panel after destination frame");
        });
        lv_obj_delete(reveal_overlay_);
        complete = LvglDisplaySource::get_instance().refresh_sync();
        if (!complete) lv_obj_invalidate(lv_screen_active());
    }
    ESP_LOGI("UI_PERF", "reveal_commit masked=%d complete=%d duration_us=%lld", masked, complete,
             static_cast<long long>(esp_timer_get_time() - start));
}

void Display::reveal_from(lv_obj_t *anchor, std::function<void()> open, uint32_t duration_ms, RevealTarget target)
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
    reveal_open_ = [this, open = std::move(open), caller = current_screen_name()]() {
        if (open && current_screen_name() == caller) open();
    };
    pending_touch_frame_us_ = esp_timer_get_time();
    // Page transitions can unload their previous screen well before the new
    // one is ready. Keep the cover below system prompts, independent of both.
    auto *overlay = reveal_overlay_ = lv_obj_create(target == RevealTarget::Page ? lv_layer_top() : lv_screen_active());
    if (overlay && target == RevealTarget::Page) lv_obj_move_background(overlay);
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
        self.clear_reveal(static_cast<lv_obj_t *>(lv_event_get_target(event)));
    }, LV_EVENT_DELETE, this);
    lock_input_for_ms(duration_ms + 30);
    auto finish = [](lv_anim_t *anim) {
        auto *self = static_cast<Display *>(lv_anim_get_user_data(anim));
        auto *sheet = self->reveal_overlay_;
        auto open = std::move(self->reveal_open_);
        const bool page = lv_obj_get_parent(sheet) == lv_layer_top();
        const bool navigate = (page || lv_obj_get_parent(sheet) == lv_screen_active()) && open &&
                              !watch_intercom::foreground_call() && !watch_intercom::monitor_page_visible();
        self->reveal_waiting_ = page && navigate;
        // Only a failed/cancelled route needs this watchdog. Normal completion
        // is tied to the state-machine commit. In-place controls never navigate.
        retire_reveal_sheet(sheet, self->reveal_waiting_ ? 1500 : 1);
        if (navigate) open();
    };
    if (!watch_ui::animate_progress(overlay, this, 0, 256, duration_ms,
            [](lv_anim_t *anim, int32_t progress) {
                auto &self = *static_cast<Display *>(lv_anim_get_user_data(anim));
                auto *sheet = self.reveal_overlay_;
                watch_ui::position_card_reveal(sheet, self.reveal_origin_, 20, progress);
                lv_obj_set_style_bg_color(sheet, lv_color_mix(lv_color_black(),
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
constexpr int kLauncherOpenPx = 22;

constexpr bool can_open_launcher(int dx, int dy, bool from_top)
{
    const int horizontal = -dx;
    if (from_top) return horizontal >= 52 && std::abs(dy) <= 14;
    return horizontal >= kLauncherOpenPx && horizontal * 10 > std::abs(dy) * 14;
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
            const bool lv_scrolling = pointer_indev_ != nullptr && lv_indev_get_scroll_obj(pointer_indev_) != nullptr;
            const bool strong_hor = (dx <= -34 && adx * 10 > ady * 16);
            const bool scrolling_ver = lv_scrolling ||
                (esp_timer_get_time() - last_scroll_us_.load(std::memory_order_acquire)) < 140000;
            if (!lv_scrolling && (strong_hor || (!scrolling_ver && dx <= -22 && adx * 10 > ady * 14))) {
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
            const bool lv_scrolling = pointer_indev_ != nullptr && lv_indev_get_scroll_obj(pointer_indev_) != nullptr;
            const bool strong_hor = (dx >= 34 && adx * 10 > ady * 16);
            const bool scrolling_ver = lv_scrolling ||
                (esp_timer_get_time() - last_scroll_us_.load(std::memory_order_acquire)) < 140000;
            if (!lv_scrolling && (strong_hor || (!scrolling_ver && dx >= 22 && adx * 10 > ady * 14))) {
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
        /* Horizontal dismiss is handled 1:1 by handle_follow_pressing; never hijack
         * vertical app-list scrolling with a non-follow ScrollRight cancel/lock! */
        return DisplayAction::Max;
    }
    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne)) {
        /* Horizontal dismiss is handled 1:1 by handle_follow_pressing. */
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
        if (screen_game_ && screen_game_->wants_4way_swipe()) {
            switch (info.direction) {
            case GestureDirection::Left: return DisplayAction::ScrollLeft;
            case GestureDirection::Right: return back_edge ? DisplayAction::EdgeScrollRight : DisplayAction::ScrollRight;
            case GestureDirection::Up: return DisplayAction::ScrollUp;
            case GestureDirection::Down: return DisplayAction::ScrollDown;
            default: return DisplayAction::Max;
            }
        }
        if (screen_game_ && screen_game_->wants_h_swipe()) {
            if (info.direction == GestureDirection::Left) return DisplayAction::ScrollLeft;
            if (back_edge) return DisplayAction::EdgeScrollRight;
            if (info.direction == GestureDirection::Right) return DisplayAction::ScrollRight;
            return DisplayAction::Max;
        }
        if (!deliberate_edge_back && pointer_indev_ != nullptr && lv_indev_get_scroll_obj(pointer_indev_) != nullptr) {
            return DisplayAction::Max;
        }
        if (back_edge) return DisplayAction::EdgeScrollRight;
        if (info.direction == GestureDirection::Right) return DisplayAction::ScrollRight;
        return DisplayAction::Max;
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
               (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail) && screen_doodle_->owns_canvas_drag()) ||
               (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera) && screen_camera_->owns_zoom_gesture()) ||
               (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album) &&
                (screen_album_->is_zoomed() || screen_album_->owns_zoom_gesture() ||
                 screen_album_->owns_video_seek_at(start) || screen_album_->is_delete_modal_open()))) {
        return DisplayAction::Max;
    }

    if (current == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album) && screen_album_->is_subview_open()) {
        if (info.direction == GestureDirection::Left) {
            return DisplayAction::ScrollLeft;
        }
        if (info.direction == GestureDirection::Right) {
            return DisplayAction::ScrollRight;
        }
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
    wake_screen(binding ? "bind_prompt" : "ota_prompt");
    if (!screen_settings_) return;
    if (!binding) {
        send_display_task([this] {
            if (!screen_settings_) return;
            const bool already_in_settings =
                (current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings));
            if (already_in_settings) {
                screen_settings_->open_binding_or_update(false, true);
                return;
            }
            screen_settings_->open_binding_or_update(false, false);
            std::string active, error;
            open_app("settings", active, error, false, [this] {
                if (screen_settings_ &&
                    current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings)) {
                    screen_settings_->open_binding_or_update(false, true);
                }
            });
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
        sleep_revoked_emote_.store(false, std::memory_order_release);
        wake_screen("overlay");
        set_lvgl_refresh_paused(false);
        // A higher priority overlay (call, alarm, OTA, etc.) replaces the envelope.
        if (screen_doodle_ && screen_doodle_->incoming_visible()) screen_doodle_->hide_incoming_overlay(false);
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

void Display::note_activity()
{
    last_activity_us_.store(esp_timer_get_time(), std::memory_order_release);
}

void Display::set_lvgl_refresh_paused(bool paused)
{
    if (lvgl_refresh_paused_ == paused) return;
    lv_display_t *disp = LvglDisplaySource::get_instance().display();
    if (!disp) disp = lv_display_get_default();
    if (!disp) return;
    if (lv_timer_t *refr_t = lv_display_get_refr_timer(disp); refr_t != nullptr) {
        if (paused) {
            lv_timer_pause(refr_t);
        } else {
            lv_timer_resume(refr_t);
        }
        lvgl_refresh_paused_ = paused;
    }
}

void Display::enter_screen_sleep()
{
    if (screen_sleeping_.exchange(true, std::memory_order_acq_rel)) return;
    const std::string cur = current_screen_name();
    (void)esp_brookesia::service::Display::get_instance().set_screen_sleep(display_output_id_, true);
    /* Pause LVGL refresh BEFORE revoking Emote so LVGL does not overwrite Emote GRAM. */
    set_lvgl_refresh_paused(true);
    if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) &&
        !watch_intercom::overlay_visible() && !factory_warning_pending_.load()) {
        sleep_revoked_emote_.store(true, std::memory_order_release);
        (void)set_active_source_role(DrawSource::Lvgl, []() {});
    }
    ESP_LOGI("Display", "Auto screen-off engaged (screen=%s, timeout=%ds)",
             cur.c_str(), watch_config::get().screen_timeout_sec);
}

void Display::wake_screen(const char *reason)
{
    const int64_t now = esp_timer_get_time();
    last_activity_us_.store(now, std::memory_order_release);
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    extern void vocat_shell_screen_activity();
    vocat_shell_screen_activity();
#endif
    if (!screen_sleeping_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    ESP_LOGI("Display", "Screen waking (%s)", reason ? reason : "activity");
    (void)esp_brookesia::service::Display::get_instance().set_screen_sleep(display_output_id_, false);
    send_display_task([this]() {
        if (screen_sleeping_.load(std::memory_order_acquire)) return;
        set_lvgl_refresh_paused(false);
        const bool restore_emote = sleep_revoked_emote_.exchange(false, std::memory_order_acq_rel);
        const bool can_emote =
            restore_emote &&
            current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) &&
            !watch_intercom::overlay_visible() &&
            !factory_warning_pending_.load() &&
            !watch_alarm::AlarmManager::get_instance().is_ringing() &&
            !WifiProvisioning::get_instance().setup_open() &&
            !(screen_doodle_ && screen_doodle_->incoming_visible()) &&
            !watch_cloud::CloudClient::get_instance().wake_word_busy();
        if (can_emote) {
            set_active_source_role(DrawSource::Emote);
        } else {
            if (auto *scr = lv_screen_active()) lv_obj_invalidate(scr);
            if (auto *top = lv_layer_top()) lv_obj_invalidate(top);
            if (auto *disp = LvglDisplaySource::get_instance().display()) {
                if (auto *refr_t = lv_display_get_refr_timer(disp)) lv_timer_ready(refr_t);
            }
        }
    });
}

void Display::check_auto_screen_sleep()
{
    const int64_t now = esp_timer_get_time();
    if (booting()) {
        last_activity_us_.store(now, std::memory_order_release);
        return;
    }
    const auto cfg = watch_config::get();
    const auto bat = battery::get();
    const bool powered = bat.valid && bat.charging;
    if (charging_state_init_ && powered != last_charging_state_) {
        if (powered) {
            wake_screen("charger_plug");
        } else {
            last_activity_us_.store(now, std::memory_order_release);
        }
    }
    last_charging_state_ = powered;
    charging_state_init_ = true;

    if (screen_sleeping_.load(std::memory_order_acquire)) {
        if (cfg.screen_timeout_sec <= 0 || (cfg.screen_on_charging && powered)) {
            wake_screen("policy_awake");
        }
        return;
    }
    if (cfg.screen_timeout_sec <= 0) return;

    const std::string cur = current_screen_name();
    const auto cloud_snap = watch_cloud::CloudClient::get_instance().snapshot();
    const bool fg_music_playing =
        ai_agents_is_any_music_playing() &&
        (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease) ||
         cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music));
    const bool ota_active =
        cloud_snap.ota_stage == watch_cloud::OtaStage::Downloading ||
        cloud_snap.ota_stage == watch_cloud::OtaStage::Verifying ||
        cloud_snap.ota_stage == watch_cloud::OtaStage::Installing ||
        cloud_snap.ota_stage == watch_cloud::OtaStage::ReadyReboot;
    const bool inhibited =
        (cfg.screen_on_charging && powered) ||
        fg_music_playing ||
        is_interaction_busy() ||
        pointer_pressed_.load(std::memory_order_acquire) ||
        reveal_overlay_ != nullptr ||
        ai_agents_conversation_active() ||
        ai_agents_is_speaking() ||
        camera_capture::is_busy() ||
        cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera) ||
        (screen_album_ && screen_album_->is_video_playing()) ||
        watch_intercom::overlay_visible() ||
        watch_intercom::foreground_call() ||
        watch_intercom::monitor_page_visible() ||
        watch_alarm::AlarmManager::get_instance().is_ringing() ||
        WifiProvisioning::get_instance().setup_open() ||
        (screen_settings_ && screen_settings_->lan_pairing_open()) ||
        (screen_doodle_ && screen_doodle_->incoming_visible()) ||
        ota_active ||
        watch_cloud::CloudClient::get_instance().wake_word_busy();
    if (inhibited) {
        last_activity_us_.store(now, std::memory_order_release);
        return;
    }

    const int64_t idle_us = now - last_activity_us_.load(std::memory_order_acquire);
    if (idle_us >= static_cast<int64_t>(cfg.screen_timeout_sec) * 1000000LL) {
        enter_screen_sleep();
    }
}

void Display::return_to_emote_for_voice(bool from_any_screen)
{
    send_display_task([this, from_any_screen]() {
        if (watch_intercom::foreground_call() || watch_intercom::monitor_page_visible()) return;
        const std::string cur = current_screen_name();
        if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
            return;
        }
        if (!from_any_screen &&
            cur != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease) &&
            cur != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music)) {
            return;
        }
        suppress_next_agent_sleep_.store(true, std::memory_order_release);
        if (!trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote))) {
            suppress_next_agent_sleep_.store(false, std::memory_order_release);
        }
    });
}

Display::TimerSnapshot Display::timer_snapshot() const
{
    TimerSnapshot out{};
    const auto ts = ScreenTimer::snapshot();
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

Display::StopwatchSnapshot Display::stopwatch_snapshot() const
{
    StopwatchSnapshot out{};
    if (!screen_stopwatch_) return out;
    const auto ss = screen_stopwatch_->snapshot();
    out.running = ss.running;
    out.elapsed_ms = ss.elapsed_ms;
    out.lap_count = ss.lap_count;
    return out;
}

bool Display::control_stopwatch(const std::string &action)
{
    if (!screen_stopwatch_) return false;
    if (action != "start" && action != "resume") {
        return send_display_task([this, action] { (void)screen_stopwatch_->control(action); });
    }
    std::string active, error;
    return open_app("stopwatch", active, error, true,
        [this, action] { (void)screen_stopwatch_->control(action); });
}

bool Display::open_wheel_with_options(const std::string &title, const std::string &options_pipe, bool auto_spin)
{
    if (!screen_game_) return false;
    const std::string clean_title = watch_config::sanitize_wheel_title(title);
    const std::string clean_opts = watch_config::sanitize_wheel_options(options_pipe);
    watch_config::update_and_save([&](watch_config::Config &c) {
        c.wheel_title = clean_title;
        c.wheel_options = clean_opts;
    });
    watch_cloud::CloudClient::get_instance().push_telemetry_now();
    std::string active, error;
    return open_app("game", active, error, true, [this, auto_spin]() {
        if (screen_game_) {
            screen_game_->open_game_direct(ScreenGame::GameEntry::Wheel, auto_spin);
        }
    }, true);
}

void Display::refresh_wheel_ui()
{
    if (!screen_game_) return;
    send_display_task([this]() {
        if (screen_game_) screen_game_->reload_wheel_config();
    });
}

void Display::refresh_camera_voice_ui()
{
    if (!screen_camera_) return;
    send_display_task([this]() {
        if (screen_camera_) screen_camera_->update_voice_btn_ui();
    });
}

bool Display::like_netease_current(std::string &title_out, bool &already_liked_out, std::string &error_out)
{
    if (!screen_netease_) {
        error_out = "网易云页面未就绪";
        return false;
    }
    struct Request {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false, expired = false, ok = false, liked = false;
        std::string title, error;
    };
    // A long transition may outlive the MCP waiter. Never capture its stack.
    auto req = std::make_shared<Request>();
    if (!send_display_task([this, req]() {
        {
            std::lock_guard<std::mutex> lk(req->mu);
            if (req->expired) return;
        }
        req->ok = screen_netease_->like_current_from_mcp(req->title, req->liked, req->error);
        std::lock_guard<std::mutex> lk(req->mu);
        req->done = true;
        req->cv.notify_one();
    })) {
        error_out = "显示任务队列繁忙";
        return false;
    }
    std::unique_lock<std::mutex> lk(req->mu);
    if (!req->cv.wait_for(lk, std::chrono::milliseconds(1500), [&]() { return req->done; })) {
        req->expired = true;
        error_out = "收藏超时，请稍后再试";
        return false;
    }
    title_out = std::move(req->title);
    already_liked_out = req->liked;
    error_out = std::move(req->error);
    return req->ok;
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

static void cancel_voice_launch()
{
    const auto id = expression::island::launch_ticket.load();
    if (id) expression::Emote::get_instance().dismiss_announcement(id);
}

void Display::launch_when_visible(uint32_t ticket, uint32_t started, DisplayAction action,
                                  bool keep_awake, std::function<void()> on_open)
{
    namespace island = esp_brookesia::expression::island;
    if (ticket != island::launch_ticket.load()) return;
    if (current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) ||
            watch_intercom::overlay_visible() || watch_alarm::AlarmManager::get_instance().is_ringing() ||
            reveal_overlay_ || is_follow_drag() || follow_settling_ || WifiProvisioning::get_instance().setup_open()) {
        cancel_voice_launch();
        return;
    }
    const uint32_t wait = island::launch_wait_ms(uint32_t(esp_timer_get_time() / 1000), started,
                                                 island::presented_ms.load());
    if (wait && task_scheduler_->post_delayed([this, ticket, started, action, keep_awake, on_open] {
        launch_when_visible(ticket, started, action, keep_awake, on_open);
    }, wait, nullptr, TASK_GROUP_NAME)) return;
    const auto presented = island::presented_ms.load();
    ESP_LOGI("Island", "launch ticket=%u visible_ms=%u", unsigned(ticket),
             presented ? unsigned(uint32_t(esp_timer_get_time() / 1000) - presented) : 0u);
    // Transition finish dismisses the hint after the frozen reveal has
    // handed off to the new page. Do not flash the clock during dispatch.
    reveal_island(action, true, keep_awake, std::move(on_open));
    if (ticket == island::launch_ticket.load()) {
        task_scheduler_->post_delayed([ticket] {
            expression::Emote::get_instance().dismiss_announcement(ticket);
        }, 2200, nullptr, TASK_GROUP_NAME);
    }
}

bool Display::open_app(const std::string &raw_app_id, std::string &active_app, std::string &error, bool keep_agent_awake,
                       std::function<void()> on_open, bool from_mcp)
{
    wake_screen("open_app");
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
    const char *launch_name = nullptr;

    if (key == "emote" || key == "home" || key == "表情" || key == "主页") {
        target = DisplayScreen::Emote;
        open_action = DisplayAction::BackToEmote;
        canonical = "emote";
    } else if (key == "launcher" || key == "apps" || key == "桌面" || key == "应用") {
        target = DisplayScreen::Launcher;
        open_action = DisplayAction::ScrollLeft;
        canonical = "launcher";
        launch_name = "桌面";
    } else if (key == "controlcenter" || key == "cc" || key == "控制中心") {
        target = DisplayScreen::ControlCenter;
        open_action = DisplayAction::OpenControlCenter;
        canonical = "control_center";
        launch_name = "控制中心";
    } else if (key == "notifications" || key == "notification" || key == "notify" || key == "通知" || key == "通知中心") {
        target = DisplayScreen::Notifications;
        open_action = DisplayAction::OpenNotifications;
        canonical = "notifications";
        launch_name = "通知中心";
    } else if (key == "minusone" || key == "minus1" || key == "widgets" || key == "负一屏" || key == "负1屏" || key == "小组件") {
        target = DisplayScreen::MinusOne;
        open_action = DisplayAction::OpenMinusOne;
        canonical = "minus_one";
        launch_name = "负一屏";
    } else if (key == "alarm" || key == "alarms" || key == "闹钟") {
        target = DisplayScreen::Alarm;
        open_action = DisplayAction::OpenAlarm;
        canonical = "alarm";
        launch_name = "闹钟";
    } else if (key == "weather" || key == "天气") {
        target = DisplayScreen::Weather;
        open_action = DisplayAction::OpenWeather;
        canonical = "weather";
        launch_name = "天气";
    } else if (key == "music" || key == "音乐" || key == "播放器") {
        target = DisplayScreen::Music;
        open_action = DisplayAction::OpenMusic;
        canonical = "music";
        launch_name = "音乐";
    } else if (key == "netease" || key == "cloudmusic" || key == "网易云" || key == "网易云音乐") {
        target = DisplayScreen::Netease;
        open_action = DisplayAction::OpenNetease;
        canonical = "netease";
        launch_name = "网易云";
    } else if (key == "album" || key == "gallery" || key == "photos" || key == "相册") {
        target = DisplayScreen::Album;
        open_action = DisplayAction::OpenAlbum;
        canonical = "album";
        launch_name = "相册";
    } else if (key == "camera" || key == "cam" || key == "相机" || key == "摄像头") {
        target = DisplayScreen::Camera;
        open_action = DisplayAction::OpenCamera;
        canonical = "camera";
        launch_name = "相机";
    } else if (key == "files" || key == "file" || key == "文件" || key == "文件管理") {
        target = DisplayScreen::Files;
        open_action = DisplayAction::OpenFiles;
        canonical = "files";
        launch_name = "文件";
    } else if (key == "stopwatch" || key == "秒表") {
        target = DisplayScreen::Stopwatch;
        open_action = DisplayAction::OpenStopwatch;
        canonical = "stopwatch";
        launch_name = "秒表";
    } else if (key == "timer" || key == "pomodoro" || key == "计时" || key == "计时器" ||
               key == "倒计时" || key == "番茄钟" || key == "番茄") {
        target = DisplayScreen::Timer;
        open_action = DisplayAction::OpenTimer;
        canonical = "timer";
        launch_name = "计时器";
    } else if (key == "game" || key == "gamehub" || key == "游戏" || key == "游戏盒" || key == "小游戏") {
        target = DisplayScreen::Game;
        open_action = DisplayAction::OpenGame;
        canonical = "game";
        launch_name = on_open ? "幸运转盘" : "游戏盒";
    } else if (key == "2048" || key == "pin" || key == "见缝插针" || key == "插针" ||
               key == "snake" || key == "贪吃蛇" ||
               key == "reflex" || key == "极速反应" || key == "反应" || key == "反应测试" ||
               key == "schulte" || key == "舒尔特" || key == "舒尔特方格" || key == "专注方格" ||
               key == "wheel" || key == "转盘" || key == "幸运转盘" ||
               key == "dice" || key == "骰子" || key == "掷骰子" ||
               key == "coin" || key == "硬币" || key == "抛硬币" ||
               key == "gamerecords" || key == "游戏记录" || key == "游戏战绩") {
        target = DisplayScreen::Game;
        open_action = DisplayAction::OpenGame;
        canonical = "game";
        ScreenGame::GameEntry entry = ScreenGame::GameEntry::Wheel;
        if (key == "2048") entry = ScreenGame::GameEntry::G2048;
        else if (key == "pin" || key == "见缝插针" || key == "插针") entry = ScreenGame::GameEntry::Pin;
        else if (key == "snake" || key == "贪吃蛇") entry = ScreenGame::GameEntry::Snake;
        else if (key == "reflex" || key == "极速反应" || key == "反应" || key == "反应测试") entry = ScreenGame::GameEntry::Reflex;
        else if (key == "schulte" || key == "舒尔特" || key == "舒尔特方格" || key == "专注方格") entry = ScreenGame::GameEntry::Schulte;
        else if (key == "dice" || key == "骰子" || key == "掷骰子") entry = ScreenGame::GameEntry::Dice;
        else if (key == "coin" || key == "硬币" || key == "抛硬币") entry = ScreenGame::GameEntry::Coin;
        else if (key == "gamerecords" || key == "游戏记录" || key == "游戏战绩") entry = ScreenGame::GameEntry::Records;
        launch_name = ScreenGame::entry_name(entry);
        auto prev_open = std::move(on_open);
        on_open = [this, entry, prev_open = std::move(prev_open)]() {
            if (screen_game_) screen_game_->open_game_direct(entry, false);
            if (prev_open) prev_open();
        };
    } else if (key == "memo" || key == "note" || key == "notes" || key == "便签" || key == "备忘" || key == "备忘录" || key == "语音便签") {
        target = DisplayScreen::Memo;
        open_action = DisplayAction::OpenMemo;
        canonical = "memo";
        launch_name = "便签";
    } else if (key == "woodfish" || key == "muyu" || key == "木鱼" || key == "电子木鱼") {
        target = DisplayScreen::Woodfish;
        open_action = DisplayAction::OpenWoodfish;
        canonical = "woodfish";
        launch_name = "木鱼";
    } else if (key == "mailbox" || key == "doodle" || key == "doodlemail" || key == "mail" ||
               key == "信箱" || key == "涂鸦信" || key == "涂鸦信箱" || key == "涂鸦" ||
               key == "doodlecompose" || key == "画涂鸦" || key == "画涂鸦信") {
        target = DisplayScreen::DoodleMail;
        open_action = DisplayAction::OpenDoodleMail;
        canonical = "mailbox";
        const bool want_compose = (key == "doodlecompose" || key == "画涂鸦" || key == "画涂鸦信");
        launch_name = want_compose ? "涂鸦画板" : "涂鸦信箱";
        auto prev_open = std::move(on_open);
        on_open = [this, want_compose, prev_open = std::move(prev_open)]() {
            if (prev_open) {
                prev_open();
            } else if (screen_doodle_) {
                screen_doodle_->open_direct(want_compose ? ScreenDoodleMail::EntryMode::Compose
                                                         : ScreenDoodleMail::EntryMode::Inbox);
            }
        };
    } else if (key == "settings" || key == "setting" || key == "设置") {
        target = DisplayScreen::Settings;
        open_action = DisplayAction::OpenSettings;
        canonical = "settings";
        launch_name = "设置";
    } else if (key == "wifi" || key == "wlan" || key == "网络" || key == "无线网络") {
        target = DisplayScreen::WifiList;
        open_action = DisplayAction::OpenWifiList;
        canonical = "wifi";
        launch_name = "WiFi";
    } else if (key == "about" || key == "硬件" || key == "关于") {
        target = DisplayScreen::About;
        open_action = DisplayAction::OpenAbout;
        canonical = "about";
        launch_name = "关于";
    } else {
        error = "不支持的应用名称，可选: emote, launcher, control_center, notifications, minus_one, alarm, weather, music, netease, album, camera, files, timer, memo, woodfish, game, mailbox, settings, wifi, about";
        return false;
    }

    const std::string target_state = BROOKESIA_DESCRIBE_TO_STR(target);
    const std::string cur = ui_state_machine_->get_current_state();
    if (target == DisplayScreen::Game && cur == target_state && !on_open) {
        on_open = [this] {
            if (screen_game_) screen_game_->open_game_direct(ScreenGame::GameEntry::Hub);
        };
    }
    if (cur == target_state && !on_open && !expression::island::launch_ticket.load()) {
        active_app = canonical;
        return true;
    }

    const bool posted = send_display_task([this, target, target_state, open_action, keep_agent_awake,
                                          hint = from_mcp ? launch_name : nullptr, on_open = std::move(on_open)]() mutable {
        cancel_voice_launch();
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
            const bool ok = ui_state_machine_->trigger_action(BROOKESIA_DESCRIBE_TO_STR(act), inline_transition || keep_agent_awake);
            if (!ok && keep_agent_awake) {
                suppress_next_agent_sleep_.store(false, std::memory_order_release);
            }
        };

        std::string st = ui_state_machine_->get_current_state();
        if (st == target_state) {
            if (on_open) on_open();
            return;
        }
        const bool started_on_emote = (st == kEmote);

        // Unified Atomic Island expansion/collapse for MCP / programmatic app opens from Emote.
        const bool is_island_app =
            (hint && (target == DisplayScreen::Launcher || target == DisplayScreen::ControlCenter ||
                      target == DisplayScreen::MinusOne || target == DisplayScreen::DoodleMail)) ||
            target == DisplayScreen::Music || target == DisplayScreen::Netease ||
            target == DisplayScreen::Notifications || target == DisplayScreen::Stopwatch || target == DisplayScreen::Timer ||
            target == DisplayScreen::WifiList || target == DisplayScreen::Settings ||
            target == DisplayScreen::Alarm || target == DisplayScreen::Weather ||
            target == DisplayScreen::Memo || target == DisplayScreen::Woodfish ||
            target == DisplayScreen::Album || target == DisplayScreen::Files ||
            target == DisplayScreen::Game || target == DisplayScreen::About ||
            target == DisplayScreen::Camera;
        if (started_on_emote && is_island_app && !is_follow_drag() && !follow_settling_) {
            if (hint && !watch_intercom::overlay_visible() && !reveal_overlay_) {
                const auto ticket = expression::Emote::get_instance().announce_app(hint);
                if (ticket) {
                    launch_when_visible(ticket, uint32_t(esp_timer_get_time() / 1000),
                                        open_action, keep_agent_awake, std::move(on_open));
                    return;
                }
            }
            reveal_island(open_action, /*programmatic=*/true, keep_agent_awake, std::move(on_open));
            return;
        }
        if (target == DisplayScreen::Emote && !keep_agent_awake && !is_follow_drag() && !follow_settling_ &&
            island_app_ != DisplayAction::Max) {
            (void)trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote));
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
             target == DisplayScreen::Alarm || target == DisplayScreen::Stopwatch || target == DisplayScreen::Timer ||
             target == DisplayScreen::Memo || target == DisplayScreen::DoodleMail);
        if ((st == kCC && target != DisplayScreen::ControlCenter && target != DisplayScreen::Settings &&
             target != DisplayScreen::Alarm && target != DisplayScreen::Weather && target != DisplayScreen::WifiList) ||
            (st == kNotif && target != DisplayScreen::Notifications && !from_notification) ||
            (st == kMinus && target != DisplayScreen::MinusOne && target != DisplayScreen::Music &&
             target != DisplayScreen::Netease &&
             target != DisplayScreen::Alarm && target != DisplayScreen::Stopwatch && target != DisplayScreen::Timer && target != DisplayScreen::Memo &&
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
        static const std::string kStopwatch = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Stopwatch);
        static const std::string kMemo = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo);
        static const std::string kWoodfish = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish);
        static const std::string kNetease = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease);
        static const std::string kDoodle = BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail);
        if ((st == kAlarm || st == kWeather || st == kMusic || st == kNetease || st == kStopwatch || st == kTimer || st == kMemo || st == kWoodfish || st == kDoodle) &&
            st != target_state) {
            trigger_with_policy(DisplayAction::BackToEmote);
            st = kEmote;
        }
        if (st != kEmote && st != kLauncher && st != target_state &&
                !(st == kSettings && target == DisplayScreen::WifiList) &&
                !(st == kCC && (target == DisplayScreen::Settings || target == DisplayScreen::Alarm ||
                                target == DisplayScreen::Weather || target == DisplayScreen::WifiList)) &&
                !from_notification &&
                !(st == kMinus && (target == DisplayScreen::Music || target == DisplayScreen::Netease ||
                                   target == DisplayScreen::Alarm || target == DisplayScreen::Stopwatch ||
                                   target == DisplayScreen::Timer || target == DisplayScreen::Memo ||
                                   target == DisplayScreen::Weather))) {
            trigger_with_policy(DisplayAction::BackToLauncher);
            st = kLauncher;
        }

        if (st == target_state) {
            if (on_open) on_open();
            return;
        }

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

bool Display::run_netease(std::function<void(ScreenNetease &)> action, bool from_mcp)
{
    std::string active, error;
    return open_app("netease", active, error, false, [this, action = std::move(action)] {
        if (screen_netease_) action(*screen_netease_);
    }, from_mcp);
}

bool Display::strike_woodfish()
{
    std::string active, error;
    return open_app("woodfish", active, error, false, [this] {
        if (screen_woodfish_) screen_woodfish_->voice_strike();
    }, true);
}

void Display::show_music_player(bool bluetooth)
{
    std::string active, error;
    open_app("music", active, error, false, [this, bluetooth] {
        screen_music_->show_player(bluetooth);
    }, true);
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
    open_app("music", active, open_error, false,
             [this, query = std::move(query), result = std::move(result), error = std::move(error)]() {
        screen_music_->show_voice_search(query, result ? &*result : nullptr, error);
    }, true);
}

void Display::open_notifications_for_alert()
{
    wake_screen("alert");
    std::string active, err;
    (void)open_app("notifications", active, err, false);
    if (auto notif = screen_notifications_) {
        send_display_task([notif]() {
            notif->on_incoming_cloud_alert();
        });
    }
}

void Display::notify_notifications_lyric()
{
    if (auto notif = screen_notifications_) {
        send_display_task([notif]() {
            notif->refresh_music_lyric();
        });
    }
}

void Display::on_doodle_arrived(uint64_t letter_id, bool silent)
{
    if (!silent) wake_screen("doodle");
    send_display_task([this, letter_id, silent]() {
        notify_status_changed_for_snapshots();
        if (!screen_doodle_) return;
        const std::string cur = current_screen_name();
        const bool in_camera = (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera));
        const bool in_doodle = (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail));
        if (in_doodle) {
            screen_doodle_->refresh_inbox_if_visible();
        }
        // Recheck on the UI thread: the original network-side busy check can be
        // stale. Busy or already showing a letter: retain the new one as unread.
        if (silent || in_camera || booting() || is_interaction_busy() || reveal_overlay_ ||
            factory_warning_pending_.load() || expression::island::launch_ticket.load() ||
            WifiProvisioning::get_instance().setup_open() || (screen_settings_ && screen_settings_->lan_pairing_open()) ||
            watch_intercom::overlay_visible() || watch_intercom::monitor_page_visible() ||
            watch_alarm::AlarmManager::get_instance().is_ringing()) return;
        screen_doodle_->show_incoming_overlay(letter_id);
        if (screen_doodle_->incoming_visible()) gesture_consumed_ = true;
    });
}

void Display::on_doodle_sent(uint64_t local_id, bool ok)
{
    (void)local_id;
    send_display_task([this, ok]() {
        if (!screen_doodle_) return;
        screen_doodle_->refresh_inbox_if_visible();
        screen_doodle_->show_toast(ok ? "已发送" : "云端发送失败", ok ? 0x34E58C : 0xFF929C);
    });
}

void Display::on_doodle_list_changed()
{
    send_display_task([this]() {
        if (screen_doodle_) screen_doodle_->refresh_inbox_if_visible();
    });
}

void Display::open_doodle_mail_direct(uint64_t replay_id, bool compose)
{
    std::string active, err;
    (void)open_app("mailbox", active, err, false, [this, replay_id, compose]() {
        if (!screen_doodle_) return;
        if (compose) screen_doodle_->open_direct(ScreenDoodleMail::EntryMode::Compose, 0);
        else if (replay_id > 0) screen_doodle_->open_direct(ScreenDoodleMail::EntryMode::Replay, replay_id);
        else screen_doodle_->open_direct(ScreenDoodleMail::EntryMode::Inbox, 0);
    }, false);
}
