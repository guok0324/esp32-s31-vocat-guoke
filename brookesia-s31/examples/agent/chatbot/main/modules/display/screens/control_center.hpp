/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "brookesia/service_manager/event/registry.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "common.hpp"

class ScreenControlCenter : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenControlCenter();
    ~ScreenControlCenter();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    /* Follow-the-finger drag support (driven by Display; slides UP from bottom: +360..0). */
    void set_drag_offset(int offset);
    void settle_drag(bool commit, bool dismissing = false);
    void mirror_live_flush(lv_display_t *display, const lv_area_t &area, bool is_scrolling);
    bool poll_background_snapshot();
    void mark_snapshot_dirty() { compositor_.mark_dirty(); }
    bool owns_slider(int x, int y) const;
    bool owns_status_swipe(int x, int y) const;
    bool dismiss_status_at(int x, int y);
    bool is_at_top() const;

private:
    void build_ui();
    void destroy_ui();
    void apply_theme_styles();

    void subscribe_services();
    void refresh_wifi_state();
    void refresh_bt_state();
    void refresh_brightness();
    void refresh_volume();
    void refresh_battery();

    void update_status_banner();
    void update_background_status();
    lv_obj_t *status_card_at(int x, int y) const;
    void update_wifi_ui();
    void update_bt_ui();
    void update_mute_ui();
    void update_weather_tile();
    void update_brightness_ui();
    void update_volume_ui();
    void show_frozen_emote(bool show);
    void sync_batt_ring_visibility();
    void run_deferred_refresh();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *bg_emote_img_ = nullptr;
    lv_image_dsc_t bg_emote_dsc_{};
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *scroll_ = nullptr;
    lv_obj_t *grab_bar_ = nullptr;
    lv_obj_t *status_pill_ = nullptr;
    lv_obj_t *status_banner_label_ = nullptr;
    lv_obj_t *batt_ring_box_ = nullptr;
    watch_ui::OrbitalRing orbital_ring_{};

    /* Row 1: Wi-Fi | Battery Ring | Bluetooth */
    lv_obj_t *wifi_btn_ = nullptr;
    lv_obj_t *wifi_icon_ = nullptr;
    lv_obj_t *wifi_arcs_[3]{};
    lv_obj_t *wifi_dot_ = nullptr;
    bool wifi_long_pressed_ = false;

    lv_obj_t *batt_arc_ = nullptr;
    lv_obj_t *batt_sub_label_ = nullptr;
    lv_obj_t *batt_pct_label_ = nullptr;
    lv_obj_t *batt_bolt_line_ = nullptr;

    lv_obj_t *bt_btn_ = nullptr;
    lv_obj_t *bt_icon_ = nullptr;
    bool bt_long_pressed_ = false;

    /* Row 2: Mute | Weather | Settings (Alarm removed, Weather moved left, Settings added) */
    lv_obj_t *mute_btn_ = nullptr;
    lv_obj_t *mute_icon_ = nullptr;
    lv_obj_t *weather_btn_ = nullptr;
    lv_obj_t *weather_icon_ = nullptr;
    lv_obj_t *weather_temp_label_ = nullptr;
    lv_obj_t *settings_btn_ = nullptr;
    lv_obj_t *settings_icon_ = nullptr;

    /* Below Row 2 (scrollable spacious glass capsules): Brightness & Volume */
    lv_obj_t *bright_slider_ = nullptr;
    lv_obj_t *bright_val_label_ = nullptr;
    lv_obj_t *vol_slider_ = nullptr;
    lv_obj_t *vol_icon_label_ = nullptr;
    lv_obj_t *vol_val_label_ = nullptr;

    lv_obj_t *ota_card_ = nullptr;
    lv_obj_t *ota_label_ = nullptr;
    lv_obj_t *ota_bar_ = nullptr;
    lv_obj_t *download_card_ = nullptr;
    lv_obj_t *download_label_ = nullptr;
    lv_obj_t *download_bar_ = nullptr;
    lv_obj_t *status_dismissing_ = nullptr;
    bool ota_card_dismissed_ = false;
    bool download_card_dismissed_ = false;

    lv_timer_t *refresh_timer_ = nullptr;
    uint32_t theme_listener_ = 0;
    uint32_t applied_theme_ = 0xFFFFFFFFu;
    bool deferred_enter_refresh_ = false;
    watch_ui::DialDragCompositor compositor_{};
    uint64_t last_snapshot_sig_ = 0;
    bool bg_services_primed_ = false;
    std::atomic<bool> is_active_{false};
    std::atomic<bool> slider_dragging_{false};

    bool wifi_on_ = false;
    bool wifi_connected_ = false;
    std::string wifi_ssid_;

    bool bt_supported_ = false;
    bool bt_on_ = false;
    bool bt_connected_ = false;
    std::string bt_peer_name_;

    bool backlight_available_ = true;
    bool volume_available_ = true;
    int brightness_ = 80;
    bool brightness_edited_ = false;
    int volume_ = 30;
    bool muted_ = false;
    int64_t last_bright_sent_us_ = 0;
    int64_t last_vol_sent_us_ = 0;

    std::vector<esp_brookesia::service::EventRegistry::SignalConnection> connections_;
};
