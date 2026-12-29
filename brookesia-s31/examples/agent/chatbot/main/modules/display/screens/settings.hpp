/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "brookesia/service_manager/event/registry.hpp"
#include "modules/display/ui/round_keyboard.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "common.hpp"

class ScreenSettings : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenSettings();
    ~ScreenSettings();

    bool owns_drag_at(const lv_point_t &point) const;

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    /* Dump the LVGL screen as base64 RGB565 over the console (debug aid). */
    void dump_screenshot();

    /* Back gesture landing on this page: step out of a sub page first.
     * Returns true when the gesture was consumed (moved back to Page::Main),
     * false when the page is already on Page::Main and the caller should leave
     * the settings screen entirely. */
    bool handle_back();

    /* Plain flag read, safe from any thread: tells Display whether a back
     * gesture should be swallowed by this page instead of leaving Settings. */
    bool is_subpage_open() const;

    /* Direct sub-page entry (e.g. long-pressing Bluetooth in Control Center):
     * opens directly into Bluetooth and returns straight back to caller on back. */
    void request_direct_bluetooth_page();
    void request_direct_cloud_page();
    void request_direct_monitor_page();
    void request_status_page() { pending_direct_page_ = Page::Status; }
    void open_binding_or_update(bool binding, bool already_in_settings);
    bool lan_pairing_open() const { return lan_pair_open_.load(); }
    void show_lan_pairing(bool remote = false);
    void close_lan_pairing();
    lv_obj_t *root_obj() const { return root_; }

private:
    enum class Page {
        Main,
        NetworkTools,
        Theme,
        Cloud,
        Monitor,
        XiaoZhi,
        Wifi,
        Bluetooth,
        BtName,
        Sound,
        VoiceWake,
        Display,
        Ota,
        About,
        Status,
        Time,
        CamVoice,
    };

    Page parent_page_of(Page page) const;

    /* UI construction */
    void build_ui();
    void destroy_ui();
    void apply_theme_styles();
    void refresh_theme_cards();
    void show_unbind_confirmation(int32_t generation);
    void close_unbind_confirmation();
    void show_monitor_confirmation();
    void close_monitor_confirmation();
    void refresh_lan_pairing(bool new_code = false);
    lv_obj_t *create_page(lv_obj_t *parent);
    lv_obj_t *create_group_title(lv_obj_t *parent, const char *text);
    lv_obj_t *create_card(lv_obj_t *parent);
    lv_obj_t *create_row(lv_obj_t *parent, const char *symbol, const char *text, uint32_t tint,
                         lv_event_cb_t cb, void *user_data, lv_obj_t **value_label, const lv_font_t *title_font = nullptr);
    lv_obj_t *create_separator(lv_obj_t *parent);
    lv_obj_t *create_sub_header(lv_obj_t *parent, const char *title);
    lv_obj_t *create_slider_page(lv_obj_t *parent, const char *title, uint32_t tint, const char *symbol,
                                 lv_obj_t **value_label, lv_obj_t **minus_btn, lv_obj_t **plus_btn);
    void show_page(Page page, bool animate = true);
    void refresh_value_labels();
    lv_timer_t *refresh_timer_ = nullptr;
    void refresh_wifi_state();
    void refresh_bluetooth_state();
    void refresh_cloud_and_about();
    void open_bt_name_editor();
    void refresh_bt_name_input();
    void save_bt_name();

    /* Service plumbing */
    bool init_wifi();
    bool init_brightness();
    bool init_volume();
    bool init_bluetooth();
    bool init_agent();
    bool init_reset();
    bool enter_process_brightness();
    bool enter_process_volume();
    bool enter_process_agent();
    bool exit_process_agent();

    bool is_backlight_available_ = false;
    bool is_volume_available_ = false;
    bool is_bluetooth_available_ = false;
    int current_brightness_ = 75;
    int current_volume_ = 70;

    Page current_page_ = Page::Main;
    Page pending_direct_page_ = Page::Main;
    bool direct_return_mode_ = false;
    std::string wifi_ssid_;
    std::string bt_name_;
    std::vector<std::string> agents_;
    std::string target_agent_;

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    watch_ui::OrbitalRing orbital_ring_{};
    lv_obj_t *page_main_ = nullptr;
    lv_obj_t *page_network_tools_ = nullptr;
    lv_obj_t *page_theme_ = nullptr;
    lv_obj_t *page_cloud_ = nullptr;
    lv_obj_t *page_monitor_ = nullptr;
    lv_obj_t *page_xiaozhi_ = nullptr;
    lv_obj_t *label_xiaozhi_value_ = nullptr;
    lv_obj_t *label_xiaozhi_code_ = nullptr;
    lv_obj_t *label_xiaozhi_hint_ = nullptr;
    lv_obj_t *page_wifi_ = nullptr;
    lv_obj_t *page_bluetooth_ = nullptr;
    lv_obj_t *page_bt_name_ = nullptr;
    lv_obj_t *page_sound_ = nullptr;
    lv_obj_t *page_voice_wake_ = nullptr;
    lv_obj_t *page_display_ = nullptr;
    lv_obj_t *page_ota_ = nullptr;
    lv_obj_t *ota_scroll_ = nullptr;
    lv_obj_t *page_about_ = nullptr;
    void build_status_page();
    void refresh_status();
    void build_time_page();
    void init_time_draft();
    void refresh_time_page(const char *override_status = nullptr);
    void step_time_field(int delta);
    void save_manual_time();
    lv_obj_t *page_status_ = nullptr;
    lv_obj_t *page_time_ = nullptr;
    lv_obj_t *page_cam_voice_ = nullptr;
    lv_obj_t *label_cam_voice_value_ = nullptr;
    lv_obj_t *label_cam_voice_toggle_ = nullptr;
    lv_obj_t *label_cam_voice_desc_ = nullptr;
    lv_obj_t *label_status_led_value_ = nullptr;
    lv_obj_t *label_time_value_ = nullptr;
    lv_obj_t *label_time_status_ = nullptr;
    lv_obj_t *time_field_btns_[5]{};
    lv_obj_t *time_field_lbls_[5]{};
    int time_draft_[5]{2026, 12, 13, 12, 0}; /* year, mon(1..12), day(1..31), hour(0..23), min(0..59) */
    int time_sel_ = 3; /* default focus on hour */
    lv_obj_t *status_music_ = nullptr;
    lv_obj_t *status_timer_ = nullptr;
    lv_obj_t *status_saver_ = nullptr;
    lv_obj_t *status_download_ = nullptr;
    lv_obj_t *status_camera_ = nullptr;
    lv_obj_t *status_ota_ = nullptr;
    lv_obj_t *status_health_ = nullptr;
    uint32_t status_music_epoch_ = 0;
    lv_obj_t *main_list_ = nullptr;
    lv_obj_t *bt_name_title_lbl_ = nullptr;
    lv_obj_t *bt_name_field_lbl_ = nullptr;
    lv_obj_t *bt_name_count_lbl_ = nullptr;
    watch_ui::RoundKeyboard bt_name_kb_{};
    std::string bt_name_draft_;
    bool bt_name_saving_ = false;

    lv_obj_t *label_theme_value_ = nullptr;
    lv_obj_t *label_monitor_main_value_ = nullptr;
    lv_obj_t *label_monitor_value_ = nullptr;
    lv_obj_t *label_monitor_permission_ = nullptr;
    lv_obj_t *label_music_app_value_ = nullptr;
    lv_obj_t *label_voice_wake_value_ = nullptr;
    lv_obj_t *label_music_wake_value_ = nullptr;
    lv_obj_t *label_shell_wake_value_ = nullptr;
    lv_obj_t *label_wake_sens_value_ = nullptr;
    lv_obj_t *label_speaker_dsp_value_ = nullptr;
    lv_obj_t *label_cloud_value_ = nullptr;
    lv_obj_t *label_wifi_value_ = nullptr;
    lv_obj_t *label_bt_value_ = nullptr;
    lv_obj_t *label_sound_value_ = nullptr;
    lv_obj_t *label_display_value_ = nullptr;
    lv_obj_t *label_screen_timeout_value_ = nullptr;
    lv_obj_t *label_screen_charging_value_ = nullptr;
    lv_obj_t *label_cc_ring_value_ = nullptr;
    lv_obj_t *label_shell_calibration_ = nullptr;
    lv_obj_t *label_ota_value_ = nullptr;
    lv_obj_t *theme_cards_[3]{};
    lv_obj_t *theme_checks_[3]{};
    std::vector<lv_obj_t *> themed_pages_;
    std::vector<lv_obj_t *> themed_rows_;
    std::vector<lv_obj_t *> themed_row_titles_;
    uint32_t theme_listener_ = 0;
    lv_obj_t *label_sound_sub_value_ = nullptr;
    lv_obj_t *cloud_id_card_ = nullptr;
    lv_obj_t *label_cloud_cid_cap_ = nullptr;
    lv_obj_t *label_cloud_cid_val_ = nullptr;
    lv_obj_t *label_cloud_status_ = nullptr;
    lv_obj_t *btn_cloud_action_ = nullptr;
    lv_obj_t *cloud_unbind_overlay_ = nullptr;
    lv_obj_t *monitor_confirmation_ = nullptr;
    std::atomic<bool> lan_pair_open_{false};
    bool lan_pair_remote_ = false;
    lv_timer_t *lan_pair_timer_ = nullptr;
    lv_obj_t *lan_pair_overlay_ = nullptr;
    lv_obj_t *lan_pair_address_ = nullptr;
    lv_obj_t *lan_pair_code_ = nullptr;
    lv_obj_t *lan_pair_hint_ = nullptr;
    lv_obj_t *lan_pair_refresh_ = nullptr;
    std::string lan_pair_ip_;
    std::string lan_pair_value_;
    int32_t cloud_unbind_generation_ = -1;
    lv_obj_t *label_cloud_btn_ = nullptr;
    lv_obj_t *ota_hero_card_ = nullptr;
    lv_obj_t *label_ota_badge_ = nullptr;
    lv_obj_t *label_ota_ver_ = nullptr;
    lv_obj_t *label_ota_meta_ = nullptr;
    lv_obj_t *ota_notes_card_ = nullptr;
    lv_obj_t *label_ota_notes_cap_ = nullptr;
    lv_obj_t *label_ota_notes_ = nullptr;
    lv_obj_t *about_ota_card_ = nullptr;
    lv_obj_t *label_about_ota_ = nullptr;
    lv_obj_t *bar_about_ota_ = nullptr;
    lv_obj_t *label_ota_bg_hint_ = nullptr;
    lv_obj_t *btn_about_ota_ = nullptr;
    lv_obj_t *label_about_ota_btn_ = nullptr;
    lv_obj_t *btn_about_goto_ota_ = nullptr;
    lv_obj_t *label_about_goto_ota_ = nullptr;
    lv_obj_t *label_display_sub_value_ = nullptr;
    lv_obj_t *label_wifi_detail_ = nullptr;
    lv_obj_t *label_bt_detail_ = nullptr;
    lv_obj_t *label_bt_name_ = nullptr;
    lv_obj_t *label_about_detail_ = nullptr;

    lv_obj_t *btn_sound_minus_ = nullptr;
    lv_obj_t *btn_sound_plus_ = nullptr;
    lv_obj_t *btn_display_minus_ = nullptr;
    lv_obj_t *btn_display_plus_ = nullptr;
    lv_obj_t *sw_bluetooth_ = nullptr;
    lv_obj_t *slider_sound_ = nullptr;
    lv_obj_t *slider_display_ = nullptr;

    esp_brookesia::service::EventRegistry::SignalConnection agent_general_event_connection_;
    esp_brookesia::service::EventRegistry::SignalConnection brightness_changed_connection_;
    esp_brookesia::service::EventRegistry::SignalConnection volume_changed_connection_;
    std::vector<esp_brookesia::service::EventRegistry::SignalConnection> service_connections_;
};
