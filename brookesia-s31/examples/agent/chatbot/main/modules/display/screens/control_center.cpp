/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "control_center.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "boost/json/object.hpp"
#include "esp_log.h"
#include "esp_timer.h"

#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "brookesia/service_helper/media/bt_speaker.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"
#include "modules/media/music_downloader.hpp"
#include "modules/power/battery.hpp"
#include "modules/power/clock_sync.hpp"
#include "modules/weather/weather_service.hpp"

using namespace esp_brookesia;
using WifiHelper = service::helper::Wifi;
using DisplayHelper = service::helper::Display;
using AudioPlaybackHelper = service::helper::AudioPlayback;
using BtSpeakerHelper = service::helper::BtSpeaker;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

constexpr const char *TAG = "ControlCenter";
constexpr int kMinBrightness = 10;
constexpr int kMaxBrightness = 100;
constexpr int kMinVolume = 0;
constexpr int kMaxVolume = 100;
constexpr int64_t kSliderSendIntervalUs = 45000;

/* Crisp 5-point lightning bolt for charging state inside Battery Ring */
static const lv_point_precise_t kBoltPts[] = {
    {9, 0}, {3, 8}, {8, 8}, {5, 16}, {12, 7}, {7, 7}, {9, 0}
};

inline lv_color_t col(uint32_t hex) { return lv_color_hex(hex); }

void style_tile_solid(lv_obj_t *btn, lv_obj_t *ico, uint32_t bg, uint32_t fg)
{
    if (!btn) return;
    const auto &t = watch_ui::theme();
    lv_obj_set_style_bg_grad_dir(btn, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_color(btn, col(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, col(t.surface_press), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, t.card_border_w, 0);
    if (t.card_border_w > 0) {
        lv_obj_set_style_border_color(btn, col(t.card_border_col), 0);
    }
    if (ico) {
        lv_obj_set_style_text_color(ico, col(fg), 0);
    }
}

} // namespace

ScreenControlCenter::ScreenControlCenter()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::ControlCenter))
{
    init_screen_ = lv_screen_active();
    build_ui();
    subscribe_services();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
        compositor_.mark_dirty();
    });
}

ScreenControlCenter::~ScreenControlCenter()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    connections_.clear();
    destroy_ui();
}

bool ScreenControlCenter::is_at_top() const
{
    return !scroll_ || lv_obj_get_scroll_y(scroll_) <= 4;
}

bool ScreenControlCenter::owns_slider(int x, int y) const
{
    if (slider_dragging_.load(std::memory_order_acquire)) {
        return true;
    }
    auto hit = [x, y](lv_obj_t *obj) -> bool {
        if (obj == nullptr || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return false;
        lv_area_t a{};
        lv_obj_get_coords(obj, &a);
        return x >= a.x1 - 12 && x <= a.x2 + 12 && y >= a.y1 - 14 && y <= a.y2 + 14;
    };
    return hit(bright_slider_) || hit(vol_slider_);
}

void ScreenControlCenter::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(root_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    bg_emote_img_ = lv_image_create(root_);
    lv_obj_set_pos(bg_emote_img_, 0, 0);
    lv_obj_set_size(bg_emote_img_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    /* Outer OrbitalRing acts as a full-watch live Battery Progress Ring (356px hugging bezel)! */
    orbital_ring_.attach(panel_, 356, 4);

    /* Pinned top grabber + compact centered status pill strictly inside the 356px battery ring chord */
    grab_bar_ = watch_ui::create_grab_bar(panel_, 15);
    status_pill_ = watch_ui::create_top_pill(panel_, "控制中心", 28, 138, &status_banner_label_, false);
    if (status_pill_) {
        lv_obj_set_height(status_pill_, 24);
    }

    /* Fixed-height layout keeps the controls inside the round panel. */
    scroll_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(scroll_);
    lv_obj_set_size(scroll_, 360, 244);
    lv_obj_set_pos(scroll_, 0, 65);
    lv_obj_remove_flag(scroll_, LV_OBJ_FLAG_SCROLLABLE);

    /* Helper: crisp 66x56 solid rounded-square tactile tile (3 tiles + 2x9px gaps = 216px, zero ring clipping!) */
    auto make_circle_tile = [&](int cx, int cy, const char *sym, const lv_font_t *fnt,
                                lv_obj_t **btn_out, lv_obj_t **ico_out) {
        constexpr int kW = 72;
        constexpr int kH = 56;
        lv_obj_t *b = lv_obj_create(scroll_);
        lv_obj_remove_style_all(b);
        lv_obj_set_style_radius(b, 18, 0);
        lv_obj_set_size(b, kW, kH);
        lv_obj_set_pos(b, cx - kW / 2, cy - kH / 2);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(b, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, fnt, 0);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_label_set_text(l, sym);
        lv_obj_center(l);

        if (btn_out) *btn_out = b;
        if (ico_out) *ico_out = l;
        return b;
    };

    /* ================= Row 1 (cy = 32): Wi-Fi | Battery | Bluetooth ================= */
    constexpr int kR1Y = 32;
    constexpr int kC1X = 98;
    constexpr int kC2X = 180;
    constexpr int kC3X = 262;

    /* (1,1) Upright vertical Wi-Fi tile: short click toggles, long press enters WifiList & returns to CC */
    {
        constexpr int kW = 72;
        constexpr int kH = 56;
        lv_obj_t *b = lv_obj_create(scroll_);
        lv_obj_remove_style_all(b);
        lv_obj_set_style_radius(b, 18, 0);
        lv_obj_set_size(b, kW, kH);
        lv_obj_set_pos(b, kC1X - kW / 2, kR1Y - kH / 2);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(b, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        wifi_btn_ = b;
        wifi_icon_ = nullptr;

        static constexpr int kArcSz[3] = {16, 28, 40};
        for (int i = 0; i < 3; ++i) {
            lv_obj_t *arc = lv_arc_create(b);
            lv_obj_remove_style_all(arc);
            lv_obj_set_size(arc, kArcSz[i], kArcSz[i]);
            lv_arc_set_bg_angles(arc, 225, 315);
            lv_arc_set_angles(arc, 0, 0);
            lv_obj_set_style_arc_width(arc, 3, LV_PART_MAIN);
            lv_obj_set_style_arc_color(arc, lv_color_white(), LV_PART_MAIN);
            lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_arc_rounded(arc, true, LV_PART_MAIN);
            lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_INDICATOR);
            lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
            lv_obj_align(arc, LV_ALIGN_CENTER, 0, 9);
            lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
            wifi_arcs_[i] = arc;
        }
        wifi_dot_ = lv_obj_create(b);
        lv_obj_remove_style_all(wifi_dot_);
        lv_obj_set_size(wifi_dot_, 5, 5);
        lv_obj_set_style_radius(wifi_dot_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(wifi_dot_, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(wifi_dot_, LV_OPA_COVER, 0);
        lv_obj_align(wifi_dot_, LV_ALIGN_CENTER, 0, 9);
        lv_obj_remove_flag(wifi_dot_, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_add_event_cb(wifi_btn_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenControlCenter *>(lv_event_get_user_data(e));
        if (!self || !Display::get_instance().is_click_allowed()) return;
        self->wifi_long_pressed_ = true;
        Display::get_instance().reveal_action(e, DisplayAction::OpenWifiList);
    }, LV_EVENT_LONG_PRESSED, this);
    lv_obj_add_event_cb(wifi_btn_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenControlCenter *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->wifi_long_pressed_) {
            self->wifi_long_pressed_ = false;
            return;
        }
        if (!Display::get_instance().is_click_allowed() || !WifiHelper::is_available()) return;
        const bool next = !self->wifi_on_;
        self->wifi_on_ = next;
        if (!next) {
            self->wifi_connected_ = false;
            self->wifi_ssid_.clear();
        }
        self->update_wifi_ui();
        self->update_status_banner();
        WifiHelper::call_function_async(
            WifiHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(next ? WifiHelper::GeneralAction::Start : WifiHelper::GeneralAction::Stop)
        );
    }, LV_EVENT_SHORT_CLICKED, this);

    /* (1,2) Crisp Solid Battery Readout Tile (66x56 — outer 356px OrbitalRing displays the progress arc;
     * zero cramped inner ring so the charging bolt and percentage never collide!) */
    {
        constexpr int kW = 72;
        constexpr int kH = 56;
        lv_obj_t *ring_box = lv_obj_create(scroll_);
        lv_obj_remove_style_all(ring_box);
        lv_obj_set_size(ring_box, kW, kH);
        lv_obj_set_pos(ring_box, kC2X - kW / 2, kR1Y - kH / 2);
        lv_obj_set_style_bg_opa(ring_box, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(ring_box, 18, 0);
        lv_obj_add_flag(ring_box, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(ring_box, LV_OBJ_FLAG_SCROLLABLE);
        batt_ring_box_ = ring_box;
        batt_arc_ = nullptr;

        batt_bolt_line_ = lv_line_create(ring_box);
        lv_line_set_points(batt_bolt_line_, kBoltPts, sizeof(kBoltPts) / sizeof(kBoltPts[0]));
        lv_obj_set_style_line_width(batt_bolt_line_, 2, 0);
        lv_obj_set_style_line_rounded(batt_bolt_line_, true, 0);
        lv_obj_align(batt_bolt_line_, LV_ALIGN_TOP_MID, 0, 6);
        lv_obj_add_flag(batt_bolt_line_, LV_OBJ_FLAG_HIDDEN);

        batt_sub_label_ = lv_label_create(ring_box);
        lv_obj_set_style_text_font(batt_sub_label_, &font_ui_14, 0);
        lv_label_set_text(batt_sub_label_, "电量");
        lv_obj_align(batt_sub_label_, LV_ALIGN_TOP_MID, 0, 6);

        batt_pct_label_ = lv_label_create(ring_box);
        lv_obj_set_style_text_font(batt_pct_label_, &font_ui_20, 0);
        lv_label_set_text(batt_pct_label_, "--%");
        lv_obj_align(batt_pct_label_, LV_ALIGN_BOTTOM_MID, 0, -6);
    }

    /* (1,3) Bluetooth: short click toggles, long press jumps directly to BT settings & returns to CC */
    make_circle_tile(kC3X, kR1Y, WI_BT, &font_icons_28, &bt_btn_, &bt_icon_);
    lv_obj_add_event_cb(bt_btn_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenControlCenter *>(lv_event_get_user_data(e));
        if (!self || !Display::get_instance().is_click_allowed()) return;
        self->bt_long_pressed_ = true;
        Display::get_instance().open_bluetooth_settings_direct();
    }, LV_EVENT_LONG_PRESSED, this);
    lv_obj_add_event_cb(bt_btn_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenControlCenter *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->bt_long_pressed_) {
            self->bt_long_pressed_ = false;
            return;
        }
        if (!Display::get_instance().is_click_allowed() || !self->bt_supported_) return;
        const bool next = !self->bt_on_;
        self->bt_on_ = next;
        if (!next) {
            self->bt_connected_ = false;
            self->bt_peer_name_.clear();
        }
        self->update_bt_ui();
        self->update_status_banner();
        BtSpeakerHelper::call_function_async(
            next ? BtSpeakerHelper::FunctionId::Start : BtSpeakerHelper::FunctionId::Stop
        );
        Display::get_instance().post_backend_task([next]() {
            watch_config::update_and_save([next](watch_config::Config &c) { c.bt_enabled = next; });
        });
    }, LV_EVENT_SHORT_CLICKED, this);

    /* ================= Row 2 (cy = 96): Mute | Weather | Settings ================= */
    constexpr int kR2Y = 96;

    /* (2,1) Mute toggle: Vivid Red when muted, dark surface when unmuted (coupled with volume) */
    make_circle_tile(kC1X, kR2Y, WI_MUTE, &font_icons, &mute_btn_, &mute_icon_);
    lv_obj_add_event_cb(mute_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenControlCenter *>(lv_event_get_user_data(e));
        if (!self) return;
        GeneralServices::get_instance().toggle_mute();
        self->muted_ = GeneralServices::get_instance().is_muted();
        self->volume_ = GeneralServices::get_instance().user_volume(self->volume_);
        self->update_mute_ui();
        self->update_volume_ui();
    }, LV_EVENT_SHORT_CLICKED, this);

    /* (2,2) Weather (solid tile with live temp) */
    make_circle_tile(kC2X, kR2Y, WI_CLOUD, &font_icons, &weather_btn_, &weather_icon_);
    lv_obj_align(weather_icon_, LV_ALIGN_TOP_MID, 0, 8);
    weather_temp_label_ = lv_label_create(weather_btn_);
    lv_obj_set_style_text_font(weather_temp_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(weather_temp_label_, lv_color_white(), 0);
    lv_label_set_text(weather_temp_label_, "天气");
    lv_obj_align(weather_temp_label_, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_add_event_cb(weather_btn_, [](lv_event_t *e) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().reveal_action(e, DisplayAction::OpenWeather);
        }
    }, LV_EVENT_SHORT_CLICKED, nullptr);

    /* (2,3) Settings */
    make_circle_tile(kC3X, kR2Y, WI_SETTINGS, &font_icons_28, &settings_btn_, &settings_icon_);
    lv_obj_add_event_cb(settings_btn_, [](lv_event_t *e) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().reveal_action(e, DisplayAction::OpenSettings);
        }
    }, LV_EVENT_SHORT_CLICKED, nullptr);

    /* ================= Equal-Width Full Capsule Sliders (216x42 — 20px+ clearance from outer ring!) ================= */
    constexpr int kSlW = 236;
    constexpr int kSlH = 46;

    /* Brightness Capsule Slider (y = 132 -> screen y=190..232) */
    bright_slider_ = lv_slider_create(scroll_);
    lv_obj_set_size(bright_slider_, kSlW, kSlH);
    lv_obj_set_pos(bright_slider_, (round_ui::kScreenSize - kSlW) / 2, 139);
    lv_slider_set_range(bright_slider_, kMinBrightness, kMaxBrightness);
    lv_slider_set_value(bright_slider_, brightness_, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(bright_slider_, 2);

    lv_obj_t *b_ico = lv_label_create(bright_slider_);
    lv_obj_set_style_text_font(b_ico, &font_icons, 0);
    lv_obj_set_style_text_color(b_ico, lv_color_white(), 0);
    lv_label_set_text(b_ico, WI_DISPLAY);
    lv_obj_align(b_ico, LV_ALIGN_LEFT_MID, 18, 0);
    lv_obj_remove_flag(b_ico, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *b_name = lv_label_create(bright_slider_);
    lv_obj_set_style_text_font(b_name, &font_ui_14, 0);
    lv_obj_set_style_text_color(b_name, lv_color_white(), 0);
    lv_label_set_text(b_name, "亮度");
    lv_obj_align(b_name, LV_ALIGN_LEFT_MID, 46, 0);
    lv_obj_remove_flag(b_name, LV_OBJ_FLAG_CLICKABLE);

    bright_val_label_ = lv_label_create(bright_slider_);
    lv_obj_set_style_text_font(bright_val_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(bright_val_label_, lv_color_white(), 0);
    lv_label_set_text(bright_val_label_, "80%");
    lv_obj_align(bright_val_label_, LV_ALIGN_RIGHT_MID, -18, 0);
    lv_obj_remove_flag(bright_val_label_, LV_OBJ_FLAG_CLICKABLE);

    auto bright_cb = [](lv_event_t *e) {
        auto *self = static_cast<ScreenControlCenter *>(lv_event_get_user_data(e));
        if (!self) return;
        const lv_event_code_t code = lv_event_get_code(e);
        if (code == LV_EVENT_PRESSED) {
            self->slider_dragging_.store(true, std::memory_order_release);
            return;
        }
        const int val = static_cast<int>(lv_slider_get_value(self->bright_slider_));
        self->brightness_ = std::clamp(val, kMinBrightness, kMaxBrightness);
        self->brightness_edited_ = true;
        char buf[12];
        std::snprintf(buf, sizeof(buf), "%d%%", self->brightness_);
        if (self->bright_val_label_) lv_label_set_text(self->bright_val_label_, buf);

        const int64_t now = esp_timer_get_time();
        const bool is_final = (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST);
        if (is_final) self->slider_dragging_.store(false, std::memory_order_release);
        if (!is_final && (now - self->last_bright_sent_us_) < kSliderSendIntervalUs) return;
        self->last_bright_sent_us_ = now;
        if (DisplayHelper::is_available()) {
            DisplayHelper::call_function_async(
                DisplayHelper::FunctionId::SetBacklightBrightness,
                static_cast<double>(Display::get_instance().output_id()),
                static_cast<double>(self->brightness_)
            );
        }
    };
    lv_obj_add_event_cb(bright_slider_, bright_cb, LV_EVENT_PRESSED, this);
    lv_obj_add_event_cb(bright_slider_, bright_cb, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(bright_slider_, bright_cb, LV_EVENT_RELEASED, this);
    lv_obj_add_event_cb(bright_slider_, bright_cb, LV_EVENT_PRESS_LOST, this);

    /* Volume Capsule Slider (y = 182 -> screen y=240..282, IDENTICAL 216x42 width/height, zero ring clipping!) */
    vol_slider_ = lv_slider_create(scroll_);
    lv_obj_set_size(vol_slider_, kSlW, kSlH);
    lv_obj_set_pos(vol_slider_, (round_ui::kScreenSize - kSlW) / 2, 195);
    lv_slider_set_range(vol_slider_, kMinVolume, kMaxVolume);
    lv_slider_set_value(vol_slider_, volume_, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(vol_slider_, 2);

    vol_icon_label_ = lv_label_create(vol_slider_);
    lv_obj_set_style_text_font(vol_icon_label_, &font_icons, 0);
    lv_obj_set_style_text_color(vol_icon_label_, lv_color_white(), 0);
    lv_label_set_text(vol_icon_label_, WI_SOUND);
    lv_obj_align(vol_icon_label_, LV_ALIGN_LEFT_MID, 18, 0);
    lv_obj_remove_flag(vol_icon_label_, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *v_name = lv_label_create(vol_slider_);
    lv_obj_set_style_text_font(v_name, &font_ui_14, 0);
    lv_obj_set_style_text_color(v_name, lv_color_white(), 0);
    lv_label_set_text(v_name, "音量");
    lv_obj_align(v_name, LV_ALIGN_LEFT_MID, 46, 0);
    lv_obj_remove_flag(v_name, LV_OBJ_FLAG_CLICKABLE);

    vol_val_label_ = lv_label_create(vol_slider_);
    lv_obj_set_style_text_font(vol_val_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(vol_val_label_, lv_color_white(), 0);
    lv_label_set_text(vol_val_label_, "30%");
    lv_obj_align(vol_val_label_, LV_ALIGN_RIGHT_MID, -18, 0);
    lv_obj_remove_flag(vol_val_label_, LV_OBJ_FLAG_CLICKABLE);

    auto vol_cb = [](lv_event_t *e) {
        auto *self = static_cast<ScreenControlCenter *>(lv_event_get_user_data(e));
        if (!self) return;
        const lv_event_code_t code = lv_event_get_code(e);
        if (code == LV_EVENT_PRESSED) {
            self->slider_dragging_.store(true, std::memory_order_release);
            return;
        }
        const int val = std::clamp(static_cast<int>(lv_slider_get_value(self->vol_slider_)), kMinVolume, kMaxVolume);
        self->volume_ = val;
        self->muted_ = (val == 0);
        self->update_mute_ui();
        if (self->vol_icon_label_) lv_label_set_text(self->vol_icon_label_, self->muted_ ? WI_MUTE : WI_SOUND);
        if (self->vol_val_label_) {
            char buf[12];
            std::snprintf(buf, sizeof(buf), "%d%%", val);
            lv_label_set_text(self->vol_val_label_, buf);
        }

        const int64_t now = esp_timer_get_time();
        const bool is_final = (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST);
        if (is_final) self->slider_dragging_.store(false, std::memory_order_release);
        if (!is_final && (now - self->last_vol_sent_us_) < kSliderSendIntervalUs) return;
        self->last_vol_sent_us_ = now;
        GeneralServices::get_instance().set_user_volume(val);
        if (AudioPlaybackHelper::is_available()) {
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::SetVolume, static_cast<double>(val));
        }
    };
    lv_obj_add_event_cb(vol_slider_, vol_cb, LV_EVENT_PRESSED, this);
    lv_obj_add_event_cb(vol_slider_, vol_cb, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(vol_slider_, vol_cb, LV_EVENT_RELEASED, this);
    lv_obj_add_event_cb(vol_slider_, vol_cb, LV_EVENT_PRESS_LOST, this);

    auto make_status_card = [&](lv_obj_t *&card, lv_obj_t *&label, lv_obj_t *&bar) {
        card = lv_obj_create(panel_);
        lv_obj_remove_style_all(card);
        lv_obj_set_size(card, 148, 34);
        lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 310);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN);
        label = lv_label_create(card);
        lv_obj_set_style_text_font(label, &font_ui_14, 0);
        bar = lv_bar_create(card);
        lv_obj_set_size(bar, 106, 3);
        lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, -5);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        lv_bar_set_range(bar, 0, 100);
    };
    make_status_card(ota_card_, ota_label_, ota_bar_);
    make_status_card(download_card_, download_label_, download_bar_);
    lv_obj_add_event_cb(ota_card_, [](lv_event_t *) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto &cloud = watch_cloud::CloudClient::get_instance();
        if (!cloud.snapshot().ota_requested_version.empty()) cloud.show_requested_ota();
        else Display::get_instance().open_binding_or_update(false);
    }, LV_EVENT_SHORT_CLICKED, nullptr);
    lv_obj_add_event_cb(download_card_, [](lv_event_t *) {
        if (!Display::get_instance().is_click_allowed()) return;
        std::string app, error;
        Display::get_instance().open_app("music", app, error);
    }, LV_EVENT_SHORT_CLICKED, nullptr);

    apply_theme_styles();
    sync_batt_ring_visibility();
    compositor_.attach(root_, panel_, bg_emote_img_, watch_ui::DragAxis::Vertical);
}

void ScreenControlCenter::sync_batt_ring_visibility()
{
    if (!orbital_ring_.arc) return;
    if (watch_config::get().cc_batt_ring) {
        lv_obj_remove_flag(orbital_ring_.arc, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(orbital_ring_.arc, LV_OBJ_FLAG_HIDDEN);
    }
}

lv_obj_t *ScreenControlCenter::status_card_at(int x, int y) const
{
    if (status_dismissing_ || owns_slider(x, y)) return nullptr;
    const lv_point_t point{x, y};
    for (auto *card : {ota_card_, download_card_}) {
        if (card && !lv_obj_has_flag(card, LV_OBJ_FLAG_HIDDEN) && lv_obj_hit_test(card, &point)) return card;
    }
    return nullptr;
}

bool ScreenControlCenter::owns_status_swipe(int x, int y) const
{
    return status_card_at(x, y) != nullptr;
}

bool ScreenControlCenter::dismiss_status_at(int x, int y)
{
    auto *card = status_card_at(x, y);
    if (!card) return false;
    status_dismissing_ = card;
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, card);
    lv_anim_set_user_data(&anim, this);
    lv_anim_set_values(&anim, 0, 100);
    lv_anim_set_duration(&anim, 180);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_custom_exec_cb(&anim, [](lv_anim_t *a, int32_t progress) {
        auto *obj = static_cast<lv_obj_t *>(a->var);
        lv_obj_set_style_translate_x(obj, progress * 2, 0);
        lv_obj_set_style_opa(obj, (100 - progress) * LV_OPA_COVER / 100, 0);
    });
    const auto finish = [](lv_anim_t *a) {
        auto *self = static_cast<ScreenControlCenter *>(lv_anim_get_user_data(a));
        auto *obj = static_cast<lv_obj_t *>(a->var);
        if (obj == self->ota_card_) self->ota_card_dismissed_ = true;
        else self->download_card_dismissed_ = true;
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_translate_x(obj, 0, 0);
        lv_obj_set_style_opa(obj, LV_OPA_COVER, 0);
        self->status_dismissing_ = nullptr;
        self->update_background_status();
    };
    lv_anim_set_completed_cb(&anim, finish);
    if (!lv_anim_start(&anim)) finish(&anim);
    return true;
}

void ScreenControlCenter::update_background_status()
{
    if (!ota_card_ || !download_card_ || status_dismissing_) return;
    using watch_cloud::OtaStage;
    using media::DownloadState;
    const auto ota = watch_cloud::CloudClient::get_instance().snapshot();
    const auto download = media::MusicDownloader::get_instance().status();
    std::string update, music;
    if (ota.ota_stage == OtaStage::Downloading) update = "更新 " + std::to_string(ota.ota_progress) + "%";
    else if (ota.ota_stage == OtaStage::Verifying) update = "更新校验";
    else if (ota.ota_stage == OtaStage::Installing) update = "更新重启";
    else if (!ota.ota_requested_version.empty()) update = "确认更新";
    else if (ota.ota_ready_to_install) update = "待安装";
    else if (ota.ota_stage == OtaStage::Installed) update = "更新完成";
    else if (ota.ota_notice) update = "有新版本";
    if (download.state == DownloadState::Downloading) {
        music = download.total_bytes > 0 ? "音乐 " + std::to_string(download.percent) + "%" : "音乐下载";
    } else if (download.state == DownloadState::Paused) music = "音乐暂停";
    else if (download.state == DownloadState::Done) music = "音乐已存";
    else if (download.state == DownloadState::Error) music = "音乐失败";

    if (ota_card_dismissed_) update.clear();
    if (download_card_dismissed_) music.clear();
    const bool both = !update.empty() && !music.empty();
    auto update_card = [both](lv_obj_t *card, lv_obj_t *label, lv_obj_t *bar, const std::string &caption,
                              int percent, int side) {
        lv_obj_set_flag(card, LV_OBJ_FLAG_HIDDEN, caption.empty());
        if (caption.empty()) return;
        lv_obj_set_width(card, both ? 70 : 148);
        lv_obj_align(card, LV_ALIGN_TOP_MID, both ? side * 38 : 0, 310);
        if (caption != lv_label_get_text(label)) lv_label_set_text(label, caption.c_str());
        lv_obj_set_flag(bar, LV_OBJ_FLAG_HIDDEN, percent < 0);
        if (percent < 0) {
            lv_obj_center(label);
        } else {
            lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 4);
            lv_obj_set_width(bar, both ? 52 : 106);
            if (lv_bar_get_value(bar) != percent) lv_bar_set_value(bar, percent, LV_ANIM_OFF);
        }
    };
    update_card(ota_card_, ota_label_, ota_bar_, update,
                ota.ota_stage == OtaStage::Downloading ? ota.ota_progress : -1, -1);
    update_card(download_card_, download_label_, download_bar_, music,
                download.state == DownloadState::Downloading && download.total_bytes > 0 ? download.percent : -1, 1);
}

void ScreenControlCenter::apply_theme_styles()
{
    if (!panel_) return;
    applied_theme_ = static_cast<uint32_t>(watch_ui::current_theme_id());
    const auto &t = watch_ui::theme();
    lv_obj_set_style_radius(ota_card_, 17, 0);
    lv_obj_set_style_bg_color(ota_card_, col(t.surface_hi), 0);
    lv_obj_set_style_bg_opa(ota_card_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(ota_label_, col(t.text), 0);
    lv_obj_set_style_bg_color(ota_bar_, col(t.track), LV_PART_MAIN);
    lv_obj_set_style_bg_color(ota_bar_, col(t.accent), LV_PART_INDICATOR);
    lv_obj_set_style_radius(download_card_, 17, 0);
    lv_obj_set_style_bg_color(download_card_, col(t.surface_hi), 0);
    lv_obj_set_style_bg_opa(download_card_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(download_label_, col(t.text), 0);
    lv_obj_set_style_bg_color(download_bar_, col(t.track), LV_PART_MAIN);
    lv_obj_set_style_bg_color(download_bar_, col(t.accent), LV_PART_INDICATOR);
    watch_ui::apply_screen_bg(panel_);
    orbital_ring_.restyle();
    watch_ui::restyle_grab_bar(grab_bar_);
    watch_ui::restyle_top_pill(status_pill_, status_banner_label_, false);

    if (batt_ring_box_) {
        lv_obj_set_style_bg_color(batt_ring_box_, col(t.surface_hi), 0);
    }
    if (batt_bolt_line_) {
        lv_obj_set_style_line_color(batt_bolt_line_, col(t.success), 0);
    }
    if (batt_sub_label_) {
        lv_obj_set_style_text_color(batt_sub_label_, col(t.text_sub), 0);
    }
    if (batt_pct_label_) {
        lv_obj_set_style_text_color(batt_pct_label_, col(t.text), 0);
    }
    style_tile_solid(weather_btn_, weather_icon_, t.weather_day, 0xFFFFFF);
    style_tile_solid(settings_btn_, settings_icon_, t.surface, t.text);
    /* White labels cross both the track and the fill. */
    watch_ui::style_capsule_slider(bright_slider_, 0x965012);
    watch_ui::style_capsule_slider(vol_slider_, 0x155A83);
}

void ScreenControlCenter::destroy_ui()
{
    applied_theme_ = 0xFFFFFFFFu;
    deferred_enter_refresh_ = false;
    compositor_.detach();
    orbital_ring_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    bg_emote_img_ = panel_ = scroll_ = grab_bar_ = status_pill_ = status_banner_label_ = batt_ring_box_ = nullptr;
    wifi_btn_ = wifi_icon_ = wifi_dot_ = batt_arc_ = batt_sub_label_ = batt_pct_label_ = batt_bolt_line_ = nullptr;
    for (int i = 0; i < 3; ++i) wifi_arcs_[i] = nullptr;
    bt_btn_ = bt_icon_ = mute_btn_ = mute_icon_ = nullptr;
    weather_btn_ = weather_icon_ = weather_temp_label_ = settings_btn_ = settings_icon_ = nullptr;
    bright_slider_ = bright_val_label_ = vol_slider_ = vol_icon_label_ = vol_val_label_ = nullptr;
    ota_card_ = ota_label_ = ota_bar_ = nullptr;
    download_card_ = download_label_ = download_bar_ = nullptr;
}

void ScreenControlCenter::subscribe_services()
{
    if (WifiHelper::is_available()) {
        connections_.push_back(WifiHelper::subscribe_event(
            WifiHelper::EventId::GeneralEventHappened,
            [this](const std::string &, const std::string &, bool) {
                Display::get_instance().send_display_task([this]() {
                    if (!root_) return;
                    refresh_wifi_state();
                    if (!is_active_.load(std::memory_order_acquire)) {
                        compositor_.mark_dirty();
                        Display::get_instance().notify_status_changed_for_snapshots();
                    }
                });
            }));
    }
    if (BtSpeakerHelper::is_available()) {
        connections_.push_back(BtSpeakerHelper::subscribe_event(
            BtSpeakerHelper::EventId::StateChanged,
            [this](const std::string &, const boost::json::object &) {
                Display::get_instance().send_display_task([this]() {
                    if (!root_) return;
                    refresh_bt_state();
                    if (!is_active_.load(std::memory_order_acquire)) {
                        compositor_.mark_dirty();
                        Display::get_instance().notify_status_changed_for_snapshots();
                    }
                });
            }));
    }
    if (AudioPlaybackHelper::is_available()) {
        connections_.push_back(AudioPlaybackHelper::subscribe_event(
            AudioPlaybackHelper::EventId::VolumeChanged,
            [this](const std::string &, double vol) {
                if (slider_dragging_.load(std::memory_order_acquire)) return;
                const int v = std::clamp(static_cast<int>(vol + 0.5), kMinVolume, kMaxVolume);
                Display::get_instance().send_display_task([this, v]() {
                    if (!root_ || slider_dragging_.load(std::memory_order_acquire)) return;
                    const bool changed = (volume_ != v || muted_ != (v == 0));
                    volume_ = v;
                    muted_ = (v == 0);
                    update_mute_ui();
                    update_volume_ui();
                    if (changed && !is_active_.load(std::memory_order_acquire)) {
                        compositor_.mark_dirty();
                    }
                });
            }));
        connections_.push_back(AudioPlaybackHelper::subscribe_event(
            AudioPlaybackHelper::EventId::MuteChanged,
            [this](const std::string &, bool muted) {
                if (slider_dragging_.load(std::memory_order_acquire)) return;
                Display::get_instance().send_display_task([this, muted]() {
                    if (!root_ || slider_dragging_.load(std::memory_order_acquire)) return;
                    muted_ = muted;
                    if (muted_) volume_ = 0;
                    else volume_ = GeneralServices::get_instance().user_volume(volume_);
                    update_mute_ui();
                    update_volume_ui();
                    if (!is_active_.load(std::memory_order_acquire)) {
                        compositor_.mark_dirty();
                    }
                });
            }));
    }
}

void ScreenControlCenter::refresh_wifi_state()
{
    if (!WifiHelper::is_available()) {
        wifi_on_ = false;
        wifi_connected_ = false;
        wifi_ssid_.clear();
        update_wifi_ui();
        update_status_banner();
        return;
    }
    WifiHelper::call_function_async(
        WifiHelper::FunctionId::GetGeneralState,
        [this](service::FunctionResult &&res) {
            if (!res.success || !res.data.has_value()) return;
            const auto *s = std::get_if<std::string>(&res.data.value());
            if (!s) return;
            WifiHelper::GeneralState st{};
            if (!BROOKESIA_DESCRIBE_STR_TO_ENUM(*s, st)) return;
            const bool on = (st == WifiHelper::GeneralState::Started ||
                             st == WifiHelper::GeneralState::Connecting ||
                             st == WifiHelper::GeneralState::Connected);
            const bool conn = (st == WifiHelper::GeneralState::Connected);
            Display::get_instance().send_display_task([this, on, conn]() {
                if (!root_) return;
                const bool changed = (wifi_on_ != on || wifi_connected_ != conn);
                wifi_on_ = on;
                wifi_connected_ = conn;
                if (!conn) wifi_ssid_.clear();
                update_wifi_ui();
                update_status_banner();
                if (changed && !is_active_.load(std::memory_order_acquire)) {
                    compositor_.mark_dirty();
                }
            });
            if (conn) {
                WifiHelper::call_function_async(
                    WifiHelper::FunctionId::GetConnectAp,
                    [this](service::FunctionResult &&ap_res) {
                        if (!ap_res.success || !ap_res.data.has_value()) return;
                        const auto *obj = std::get_if<boost::json::object>(&ap_res.data.value());
                        if (!obj) return;
                        WifiHelper::ConnectApInfo info{};
                        if (!BROOKESIA_DESCRIBE_FROM_JSON(*obj, info)) return;
                        Display::get_instance().send_display_task([this, ssid = info.ssid]() {
                            if (!root_) return;
                            const bool changed = (wifi_ssid_ != ssid);
                            wifi_ssid_ = ssid;
                            update_status_banner();
                            if (changed && !is_active_.load(std::memory_order_acquire)) {
                                compositor_.mark_dirty();
                            }
                        });
                    });
            }
        });
}

void ScreenControlCenter::refresh_bt_state()
{
    if (!BtSpeakerHelper::is_available()) {
        bt_supported_ = false;
        bt_on_ = false;
        bt_connected_ = false;
        bt_peer_name_.clear();
        update_bt_ui();
        update_status_banner();
        return;
    }
    BtSpeakerHelper::call_function_async(
        BtSpeakerHelper::FunctionId::GetState,
        [this](service::FunctionResult &&res) {
            if (!res.success || !res.data.has_value()) return;
            const auto *obj = std::get_if<boost::json::object>(&res.data.value());
            if (!obj) return;
            BtSpeakerHelper::State st{};
            if (!BROOKESIA_DESCRIBE_FROM_JSON(*obj, st)) return;
            const bool sup = st.is_supported;
            const bool en = st.is_started || st.general_state == BtSpeakerHelper::GeneralState::Starting ||
                            st.general_state == BtSpeakerHelper::GeneralState::Started;
            const bool conn = st.is_connected;
            std::string peer = (conn && st.connection.has_value()) ? st.connection->name : std::string{};
            Display::get_instance().send_display_task([this, sup, en, conn, peer]() {
                if (!root_) return;
                const bool new_on = sup && en;
                const bool new_conn = new_on && conn;
                const std::string new_peer = new_conn ? peer : std::string{};
                const bool changed = (bt_supported_ != sup || bt_on_ != new_on ||
                                      bt_connected_ != new_conn || bt_peer_name_ != new_peer);
                bt_supported_ = sup;
                bt_on_ = new_on;
                bt_connected_ = new_conn;
                bt_peer_name_ = new_peer;
                update_bt_ui();
                update_status_banner();
                if (changed && !is_active_.load(std::memory_order_acquire)) {
                    compositor_.mark_dirty();
                }
            });
        });
}

void ScreenControlCenter::refresh_brightness()
{
    if (!DisplayHelper::is_available()) {
        backlight_available_ = false;
        return;
    }
    DisplayHelper::call_function_async(
        DisplayHelper::FunctionId::GetBacklightBrightness,
        static_cast<double>(Display::get_instance().output_id()),
        [this](service::FunctionResult &&res) {
            if (!res.success || !res.data.has_value()) return;
            const auto *v = std::get_if<double>(&res.data.value());
            if (!v) return;
            const int b = std::clamp(static_cast<int>(*v + 0.5), kMinBrightness, kMaxBrightness);
            Display::get_instance().send_display_task([this, b]() {
                if (!root_ || brightness_edited_) return;
                const bool changed = (brightness_ != b);
                brightness_ = b;
                update_brightness_ui();
                if (changed && !is_active_.load(std::memory_order_acquire)) {
                    compositor_.mark_dirty();
                }
            });
        });
}

void ScreenControlCenter::refresh_volume()
{
    volume_ = GeneralServices::get_instance().user_volume(volume_);
    muted_ = GeneralServices::get_instance().is_muted();
    update_mute_ui();
    update_volume_ui();
}

void ScreenControlCenter::refresh_battery()
{
    if (!batt_pct_label_) return;
    const auto b = battery::get();
    if (!b.valid) {
        lv_label_set_text(batt_pct_label_, "--%");
        if (batt_bolt_line_) lv_obj_add_flag(batt_bolt_line_, LV_OBJ_FLAG_HIDDEN);
        if (batt_sub_label_) lv_obj_remove_flag(batt_sub_label_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    const int pct = std::clamp(b.percent, 0, 100);
    const auto &t = watch_ui::theme();
    if (watch_config::get().cc_batt_ring) {
        uint32_t arc_col = t.accent;
        if (b.charging) arc_col = t.success;
        else if (pct <= 15) arc_col = t.danger;
        else if (pct <= 35) arc_col = t.warn;
        orbital_ring_.set_progress(pct, arc_col);
    }

    char pbuf[12];
    std::snprintf(pbuf, sizeof(pbuf), "%d%%", pct);
    lv_label_set_text(batt_pct_label_, pbuf);
    lv_obj_set_style_text_color(batt_pct_label_, col(b.charging ? t.success : t.text), 0);

    if (b.charging) {
        if (batt_bolt_line_) lv_obj_remove_flag(batt_bolt_line_, LV_OBJ_FLAG_HIDDEN);
        if (batt_sub_label_) lv_obj_add_flag(batt_sub_label_, LV_OBJ_FLAG_HIDDEN);
    } else {
        if (batt_bolt_line_) lv_obj_add_flag(batt_bolt_line_, LV_OBJ_FLAG_HIDDEN);
        if (batt_sub_label_) lv_obj_remove_flag(batt_sub_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenControlCenter::update_status_banner()
{
    if (!status_banner_label_) return;
    std::string text;
    if (wifi_connected_ && !wifi_ssid_.empty()) {
        text += "Wi-Fi: " + watch_ui::sanitize_text(wifi_ssid_, &font_ui_14);
    }
    if (bt_connected_) {
        if (!text.empty()) text += "  ·  ";
        text += "蓝牙: " + (bt_peer_name_.empty() ? std::string("已连接") : watch_ui::sanitize_text(bt_peer_name_, &font_ui_14));
    }
    if (text.empty()) {
        if (watch_clock::is_calibrated()) {
            time_t now = std::time(nullptr);
            struct tm tm_now{};
            localtime_r(&now, &tm_now);
            static constexpr const char *kWday[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
            char dbuf[40];
            std::snprintf(dbuf, sizeof(dbuf), "%d月%d日 %s %02d:%02d",
                          tm_now.tm_mon + 1, tm_now.tm_mday, kWday[tm_now.tm_wday % 7],
                          tm_now.tm_hour, tm_now.tm_min);
            text = dbuf;
        } else {
            text = watch_clock::offline_status_label();
        }
    }
    if (std::strcmp(lv_label_get_text(status_banner_label_), text.c_str()) != 0) {
        lv_label_set_text(status_banner_label_, text.c_str());
        if (!is_active_.load(std::memory_order_acquire) || compositor_.is_compositing()) {
            compositor_.pause_live_anims();
        }
    }
}

void ScreenControlCenter::update_wifi_ui()
{
    const auto &t = watch_ui::theme();
    const uint32_t bg = wifi_on_ ? t.accent : t.surface;
    const uint32_t fg = wifi_on_ ? t.accent_fg : t.text;
    style_tile_solid(wifi_btn_, wifi_icon_, bg, fg);
    for (int i = 0; i < 3; ++i) {
        if (wifi_arcs_[i]) lv_obj_set_style_arc_color(wifi_arcs_[i], col(fg), LV_PART_MAIN);
    }
    if (wifi_dot_) lv_obj_set_style_bg_color(wifi_dot_, col(fg), 0);
}

void ScreenControlCenter::update_bt_ui()
{
    const auto &t = watch_ui::theme();
    style_tile_solid(bt_btn_, bt_icon_,
                     bt_on_ ? t.accent : t.surface,
                     bt_on_ ? t.accent_fg : t.text);
}

void ScreenControlCenter::update_mute_ui()
{
    const auto &t = watch_ui::theme();
    style_tile_solid(mute_btn_, mute_icon_,
                     muted_ ? t.danger : t.surface,
                     muted_ ? 0xFFFFFF : t.text);
}

void ScreenControlCenter::update_weather_tile()
{
    if (!weather_temp_label_) return;
    const auto ws = watch_weather::WeatherService::get_instance().snapshot();
    if (ws.valid) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d°C", ws.temp);
        lv_label_set_text(weather_temp_label_, buf);
    } else {
        lv_label_set_text(weather_temp_label_, "天气");
    }
}

void ScreenControlCenter::update_brightness_ui()
{
    if (bright_slider_ && !slider_dragging_.load(std::memory_order_acquire)) {
        lv_slider_set_value(bright_slider_, brightness_, LV_ANIM_OFF);
    }
    if (bright_val_label_) {
        char buf[12];
        std::snprintf(buf, sizeof(buf), "%d%%", brightness_);
        lv_label_set_text(bright_val_label_, buf);
    }
}

void ScreenControlCenter::update_volume_ui()
{
    if (vol_slider_ && !slider_dragging_.load(std::memory_order_acquire)) {
        lv_slider_set_value(vol_slider_, volume_, LV_ANIM_OFF);
    }
    if (vol_icon_label_) {
        lv_label_set_text(vol_icon_label_, muted_ ? WI_MUTE : WI_SOUND);
    }
    if (vol_val_label_) {
        char buf[12];
        std::snprintf(buf, sizeof(buf), "%d%%", volume_);
        lv_label_set_text(vol_val_label_, buf);
    }
}

void ScreenControlCenter::show_frozen_emote(bool show)
{
    if (!bg_emote_img_) return;
    if (!show) {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const uint8_t *data = nullptr;
    uint32_t w = 0, h = 0;
    if (brookesia_emote_get_frozen_frame(&data, &w, &h) && data && w > 0 && h > 0) {
        bg_emote_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        bg_emote_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        bg_emote_dsc_.header.w = w;
        bg_emote_dsc_.header.h = h;
        bg_emote_dsc_.header.stride = w * 2;
        bg_emote_dsc_.data_size = w * h * 2;
        bg_emote_dsc_.data = data;
        lv_image_set_src(bg_emote_img_, &bg_emote_dsc_);
        lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenControlCenter::mirror_live_flush(lv_display_t *display, const lv_area_t &area, bool is_scrolling)
{
    if (!is_active_.load(std::memory_order_acquire) || status_dismissing_ != nullptr) return;
    compositor_.mirror_live_flush(display, area, is_scrolling);
}

bool ScreenControlCenter::poll_background_snapshot()
{
    if (is_active_.load(std::memory_order_acquire) || !root_ || !panel_) return false;
    if (!bg_services_primed_) {
        bg_services_primed_ = true;
        refresh_wifi_state();
        refresh_bt_state();
        refresh_brightness();
    }
    const uint32_t theme_id = static_cast<uint32_t>(watch_ui::current_theme_id());
    const auto batt = battery::get();
    const int batt_pct = batt.valid ? std::clamp(batt.percent, 0, 100) : 50;
    const auto ws = watch_weather::WeatherService::get_instance().snapshot();
    const int vol = GeneralServices::get_instance().user_volume(volume_);
    const bool muted = GeneralServices::get_instance().is_muted();
    const auto ota = watch_cloud::CloudClient::get_instance().snapshot();
    const auto dl = media::MusicDownloader::get_instance().status();
    const bool ring_on = watch_config::get().cc_batt_ring;

    uint64_t sig = 1469598103934665603ULL;
    auto mix = [&sig](uint64_t v) { sig ^= v; sig *= 1099511628211ULL; };
    mix(theme_id);
    mix((wifi_on_ ? 1u : 0u) | (wifi_connected_ ? 2u : 0u) |
        (bt_on_ ? 4u : 0u) | (bt_connected_ ? 8u : 0u) |
        (muted ? 16u : 0u) | (ring_on ? 32u : 0u) |
        ((batt.valid && batt.charging) ? 64u : 0u));
    mix(static_cast<uint64_t>(brightness_ & 0xFF) | (static_cast<uint64_t>(vol & 0xFF) << 8) |
        (static_cast<uint64_t>(batt_pct & 0xFF) << 16));
    mix(static_cast<uint64_t>(ws.valid ? (ws.temp + 200) : 0) |
        (static_cast<uint64_t>(static_cast<uint8_t>(ota.ota_stage)) << 16) |
        (static_cast<uint64_t>(ota.ota_progress & 0xFF) << 24) |
        (static_cast<uint64_t>(static_cast<uint8_t>(dl.state)) << 32) |
        (static_cast<uint64_t>(dl.percent & 0xFF) << 40));
    for (unsigned char c : wifi_ssid_) mix(c);
    for (unsigned char c : bt_peer_name_) mix(c);

    const bool dirty = compositor_.consume_dirty();
    if (compositor_.has_snapshot() && !dirty && sig == last_snapshot_sig_) {
        return false;
    }
    if (applied_theme_ != theme_id) {
        apply_theme_styles();
    }
    ota_card_dismissed_ = false;
    download_card_dismissed_ = false;
    refresh_volume();
    sync_batt_ring_visibility();
    refresh_battery();
    update_wifi_ui();
    update_bt_ui();
    update_brightness_ui();
    update_weather_tile();
    update_status_banner();
    update_background_status();
    if (compositor_.capture_from_panel()) {
        last_snapshot_sig_ = sig;
        return true;
    }
    return false;
}

void ScreenControlCenter::run_deferred_refresh()
{
    if (!deferred_enter_refresh_) return;
    deferred_enter_refresh_ = false;
    refresh_volume();
    sync_batt_ring_visibility();
    refresh_battery();
    update_weather_tile();
    refresh_wifi_state();
    refresh_bt_state();
    refresh_brightness();
    update_background_status();
}

void ScreenControlCenter::set_drag_offset(int offset)
{
    if (!panel_) return;
    if (!refresh_timer_ || !lv_timer_get_paused(refresh_timer_)) {
        if (refresh_timer_) lv_timer_pause(refresh_timer_);
        lv_anim_delete(panel_, nullptr);
    }
    const int clamped = std::clamp(offset, 0, round_ui::kScreenSize);
    compositor_.set_offset(clamped);
}

void ScreenControlCenter::settle_drag(bool commit, bool dismissing)
{
    if (!panel_ || !is_active_.load(std::memory_order_acquire)) {
        Display::get_instance().follow_settling_ = false;
        return;
    }
    lv_anim_delete(panel_, nullptr);
    const int cur = compositor_.offset();
    const bool go_emote = dismissing ? commit : !commit;
    const int target = go_emote ? round_ui::kScreenSize : 0;
    const int dist = std::abs(target - cur);

    Display::get_instance().begin_transition_sample(false, go_emote);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, panel_);
    lv_anim_set_values(&a, cur, target);
    lv_anim_set_duration(&a, std::clamp(dist * 150 / round_ui::kScreenSize + 45, 70, 175));
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_user_data(&a, this);
    lv_anim_set_custom_exec_cb(&a, [](lv_anim_t *anim, int32_t v) {
        auto *self = static_cast<ScreenControlCenter *>(lv_anim_get_user_data(anim));
        self->compositor_.set_offset(v);
    });
    const auto complete = [](lv_anim_t *anim) {
        auto *self = static_cast<ScreenControlCenter *>(anim->user_data);
        auto &disp = Display::get_instance();
        disp.follow_settling_ = false;
        if (!self || !self->panel_ || !self->is_active_.load(std::memory_order_acquire)) return;
        const bool went_emote = (self->compositor_.offset() >= round_ui::kScreenSize / 2);
        disp.end_transition_sample(false, went_emote);
        if (went_emote) {
            self->compositor_.finish_drag(false);
            /* Keep frozen Emote backdrop displayed while switching DrawSource -> Emote */
            if (disp.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote))) {
                return;
            }
        }
        self->compositor_.finish_drag(true);
        if (self->compositor_.consume_dirty()) {
            self->deferred_enter_refresh_ = true;
        }
        self->run_deferred_refresh();
        if (self->refresh_timer_) {
            lv_timer_resume(self->refresh_timer_);
        }
    };
    lv_anim_set_completed_cb(&a, complete);
    if (dist <= 2 || lv_anim_start(&a) == nullptr) {
        compositor_.set_offset(target);
        complete(&a);
    }
}

bool ScreenControlCenter::on_enter(const std::string &from_state, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    slider_dragging_.store(false, std::memory_order_release);
    brightness_edited_ = false;
    wifi_long_pressed_ = false;
    bt_long_pressed_ = false;

    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (applied_theme_ != static_cast<uint32_t>(watch_ui::current_theme_id())) {
        apply_theme_styles();
    }
    auto &disp = Display::get_instance();
    const bool follow = disp.is_follow_drag();
    const bool fast_snap = follow && compositor_.has_snapshot();

    if (fast_snap) {
        // Snapshot is already pre-rendered with latest Wi-Fi/BT/brightness/volume/battery.
        // Skip synchronous widget refreshes on drag start for instant 60 fps first frame.
        deferred_enter_refresh_ = true;
    } else {
        refresh_volume();
        sync_batt_ring_visibility();
        refresh_battery();
        update_wifi_ui();
        update_bt_ui();
        update_weather_tile();
        update_status_banner();
        ota_card_dismissed_ = false;
        download_card_dismissed_ = false;
        if (follow) {
            deferred_enter_refresh_ = true;
        } else {
            deferred_enter_refresh_ = false;
            refresh_wifi_state();
            refresh_bt_state();
            refresh_brightness();
            update_background_status();
        }
    }

    const int init_y = follow ? std::clamp(disp.follow_offset(), 0, round_ui::kScreenSize)
                              : (from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) ? 48 : 0);
    lv_anim_delete(panel_, nullptr);
    if (follow || init_y > 0) {
        compositor_.set_offset(init_y);
    } else {
        compositor_.reset();
    }

    lv_screen_load(root_);

    if (!refresh_timer_) {
        refresh_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenControlCenter *>(lv_timer_get_user_data(t));
            if (!self || !self->is_active_.load(std::memory_order_acquire)) return;
            if (Display::get_instance().is_interaction_busy()) return;
            self->refresh_battery();
            self->update_weather_tile();
            self->update_status_banner();
            self->update_background_status();
        }, 2000, this);
    }
    if (follow && refresh_timer_) {
        lv_timer_pause(refresh_timer_);
    } else if (refresh_timer_) {
        lv_timer_resume(refresh_timer_);
    }

    BROOKESIA_CHECK_FALSE_RETURN(
        disp.set_active_source_role(Display::DrawSource::Lvgl, [this, follow, init_y]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
            if (!follow && init_y > 0) {
                Display::get_instance().begin_transition_sample(false, false);
                lv_anim_t a;
                lv_anim_init(&a);
                lv_anim_set_var(&a, panel_);
                lv_anim_set_user_data(&a, this);
                lv_anim_set_values(&a, init_y, 0);
                lv_anim_set_duration(&a, 140);
                lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
                lv_anim_set_custom_exec_cb(&a, [](lv_anim_t *anim, int32_t v) {
                    auto *self = static_cast<ScreenControlCenter *>(lv_anim_get_user_data(anim));
                    self->compositor_.set_offset(v);
                });
                const auto complete = [](lv_anim_t *anim) {
                    auto *self = static_cast<ScreenControlCenter *>(anim->user_data);
                    if (self) {
                        self->compositor_.finish_drag(true);
                    }
                    Display::get_instance().end_transition_sample(false, false);
                };
                lv_anim_set_completed_cb(&a, complete);
                if (!lv_anim_start(&a)) {
                    compositor_.set_offset(0);
                    complete(&a);
                }
            }
        }), false, "Failed to activate LVGL display source");

    return true;
}

bool ScreenControlCenter::on_exit(const std::string &to_state, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    slider_dragging_.store(false, std::memory_order_release);
    deferred_enter_refresh_ = false;
    if (status_dismissing_) {
        lv_anim_delete(status_dismissing_, nullptr);
        lv_obj_set_style_translate_x(status_dismissing_, 0, 0);
        lv_obj_set_style_opa(status_dismissing_, LV_OPA_COVER, 0);
        status_dismissing_ = nullptr;
    }
    Display::get_instance().follow_settling_ = false;
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    const bool to_emote = (to_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
    if (panel_) {
        lv_anim_delete(panel_, nullptr);
        if (!to_emote) {
            compositor_.reset(false);
        } else {
            compositor_.pause_live_anims();
        }
    }
    Display::get_instance().cancel_transition_sample(false);
    if (!to_emote) {
        show_frozen_emote(false);
        if (init_screen_) {
            lv_screen_load(init_screen_);
        }
    }
    return true;
}
