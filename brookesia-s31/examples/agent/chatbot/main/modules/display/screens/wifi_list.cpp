/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "wifi_list.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;

using namespace esp_brookesia;
using WifiHelper = service::helper::Wifi;
using WifiGeneralAction = service::helper::Wifi::GeneralAction;
using WifiGeneralEvent = service::helper::Wifi::GeneralEvent;
using WifiGeneralState = service::helper::Wifi::GeneralState;

namespace {
constexpr const char *TAG = "ScreenWifiList";

constexpr int kCardW = 282;
constexpr int kCardX = (360 - kCardW) / 2;
constexpr int kRowH = 56;

void style_card(lv_obj_t *obj, uint32_t color, int radius)
{
    watch_ui::style_card(obj, color, radius, 0);
    watch_ui::attach_press_style(obj, watch_ui::theme().surface_hi);
}

lv_obj_t *make_section_header(lv_obj_t *parent, const char *text)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_set_width(lbl, kCardW - 12);
    lv_obj_set_style_text_font(lbl, &font_ui_14, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(watch_ui::theme().text_sub), 0);
    lv_obj_set_style_pad_left(lbl, 10, 0);
    lv_obj_set_style_pad_top(lbl, 2, 0);
    lv_label_set_text(lbl, text);
    lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
    return lbl;
}

}  // namespace

ScreenWifiList::ScreenWifiList()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::WifiList))
{
    init_screen_ = lv_screen_active();
    build_ui();

    if (WifiHelper::is_available()) {
        wifi_event_conn_ = WifiHelper::subscribe_event(
            WifiHelper::EventId::GeneralEventHappened,
            [this](const std::string &, const std::string &general_event, bool) {
                Display::get_instance().send_display_task([this, general_event]() {
                    on_wifi_general_event(general_event);
                });
            });
    }
}

ScreenWifiList::~ScreenWifiList()
{
    ++*scan_request_;
    scan_conn_.disconnect();
    wifi_event_conn_.disconnect();
    stop_scan_animation();
    stop_connect_timers();
    destroy_ui();
}

bool ScreenWifiList::on_enter(const std::string &, const std::string &)
{
    active_ = true;
    connecting_ = false;
    waiting_disconnect_ = false;
    waiting_start_ = false;
    long_press_consumed_ = false;
    close_connect_modal();
    stop_connect_timers();

    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (root_ != nullptr) {
        watch_ui::apply_screen_bg(root_);
        const auto &t = watch_ui::theme();
        if (styled_theme_ != static_cast<uint8_t>(t.id)) {
            // This screen is cached: refresh it in place without a new scan or pool.
            styled_theme_ = static_cast<uint8_t>(t.id);
            for (auto *icon : {back_icon_, scan_icon_}) {
                lv_obj_set_style_bg_color(lv_obj_get_parent(icon), lv_color_hex(t.surface), 0);
                watch_ui::attach_press_style(lv_obj_get_parent(icon), t.surface_hi);
            }
            lv_obj_set_style_text_color(back_icon_, lv_color_hex(t.text), 0);
            lv_obj_set_style_text_color(scan_icon_, lv_color_hex(t.accent), 0);
            lv_obj_set_style_text_color(title_, lv_color_hex(t.text), 0);
            for (auto *label : {saved_header_, nearby_header_, status_label_}) {
                lv_obj_set_style_text_color(label, lv_color_hex(t.text_sub), 0);
            }
            for (auto &slot : rows_) {
                watch_ui::attach_press_style(slot.row, t.surface_hi);
                lv_obj_set_style_text_color(slot.name_label, lv_color_hex(t.text), 0);
                lv_obj_set_style_bg_color(slot.more_btn, lv_color_hex(t.surface_hi), 0);
                lv_obj_set_style_bg_color(slot.more_btn, lv_color_hex(t.accent), LV_STATE_PRESSED);
                lv_obj_set_style_text_color(lv_obj_get_child(slot.more_btn, 0), lv_color_hex(t.text_sub), 0);
                if (!slot.ssid.empty()) update_row_slot(slot);
            }
        }
        if (!Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl)) {
            ESP_LOGE(TAG, "Failed to activate LVGL display source");
        }
        lv_screen_load(root_);
    }
    request_scan(!has_cached_results_);
    return true;
}

bool ScreenWifiList::on_exit(const std::string &, const std::string &)
{
    active_ = false;
    connecting_ = false;
    waiting_disconnect_ = false;
    waiting_start_ = false;
    ++*scan_request_;
    scan_conn_.disconnect();
    stop_scan_animation();
    stop_connect_timers();
    close_connect_modal();
    if (WifiHelper::is_available()) {
        WifiHelper::call_function_async(WifiHelper::FunctionId::TriggerScanStop);
    }
    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }
    return true;
}

void ScreenWifiList::build_ui()
{
    const auto &t = watch_ui::theme();
    styled_theme_ = static_cast<uint8_t>(t.id);
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root_, lv_color_hex(t.bg), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    /* Back */
    lv_obj_t *back = lv_obj_create(root_);
    style_card(back, t.surface, LV_RADIUS_CIRCLE);
    lv_obj_set_size(back, 38, 38);
    lv_obj_set_ext_click_area(back, 5);
    lv_obj_set_pos(back, 88, 37);
    lv_obj_add_event_cb(back, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action("ScrollRight");
        }
    }, LV_EVENT_SHORT_CLICKED, nullptr);
    back_icon_ = lv_label_create(back);
    lv_obj_set_style_text_font(back_icon_, &font_icons, 0);
    lv_obj_set_style_text_color(back_icon_, lv_color_hex(t.text), 0);
    lv_label_set_text(back_icon_, WI_BACK);
    lv_obj_center(back_icon_);

    /* Rescan */
    lv_obj_t *scan = lv_obj_create(root_);
    style_card(scan, t.surface, LV_RADIUS_CIRCLE);
    lv_obj_set_size(scan, 38, 38);
    lv_obj_set_ext_click_area(scan, 5);
    lv_obj_align(scan, LV_ALIGN_TOP_RIGHT, -88, 37);
    lv_obj_add_event_cb(scan, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenWifiList *>(lv_event_get_user_data(e))) {
            self->request_scan(true);
        }
    }, LV_EVENT_SHORT_CLICKED, this);
    scan_icon_ = lv_label_create(scan);
    lv_obj_set_style_text_font(scan_icon_, &font_icons, 0);
    lv_obj_set_style_text_color(scan_icon_, lv_color_hex(t.accent), 0);
    lv_label_set_text(scan_icon_, WI_REFRESH);
    lv_obj_center(scan_icon_);

    /* Title */
    title_ = lv_label_create(root_);
    lv_obj_set_style_text_font(title_, &font_ui_20, 0);
    lv_obj_set_style_text_color(title_, lv_color_hex(t.text), 0);
    lv_obj_align(title_, LV_ALIGN_TOP_MID, 0, 44);
    lv_label_set_text(title_, "WLAN");

    /* Scrollable list container */
    list_container_ = lv_obj_create(root_);
    lv_obj_remove_style_all(list_container_);
    lv_obj_set_size(list_container_, kCardW, 206);
    lv_obj_set_pos(list_container_, kCardX, 80);
    lv_obj_set_style_bg_opa(list_container_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(list_container_, 0, 0);
    lv_obj_set_style_pad_bottom(list_container_, 20, 0);
    lv_obj_set_style_pad_row(list_container_, 7, 0);
    lv_obj_set_flex_flow(list_container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list_container_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list_container_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);
    lv_obj_add_event_cb(list_container_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL_END, nullptr);

    saved_header_ = make_section_header(list_container_, "已保存的 Wi-Fi");
    nearby_header_ = make_section_header(list_container_, "附近网络");

    /* Pre-create row pool once */
    for (size_t i = 0; i < kMaxRows; ++i) {
        RowSlot &slot = rows_[i];
        slot.row = lv_obj_create(list_container_);
        style_card(slot.row, t.surface, 18);
        lv_obj_set_size(slot.row, kCardW, kRowH);
        lv_obj_set_style_pad_all(slot.row, 0, 0);
        lv_obj_add_flag(slot.row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(slot.row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(slot.row, LV_OBJ_FLAG_HIDDEN);

        slot.name_label = lv_label_create(slot.row);
        lv_obj_set_style_text_font(slot.name_label, &font_ui_20, 0);
        lv_obj_set_style_text_color(slot.name_label, lv_color_hex(t.text), 0);
        lv_label_set_text(slot.name_label, "");
        lv_label_set_long_mode(slot.name_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_width(slot.name_label, kCardW - 72);
        lv_obj_set_pos(slot.name_label, 14, 6);

        slot.info_label = lv_label_create(slot.row);
        lv_obj_set_style_text_font(slot.info_label, &font_ui_14, 0);
        lv_obj_set_style_text_color(slot.info_label, lv_color_hex(t.text_sub), 0);
        lv_label_set_text(slot.info_label, "");
        lv_obj_set_pos(slot.info_label, 14, 33);

        /* Right '>' detail button for saved & connected Wi-Fi */
        slot.more_btn = lv_obj_create(slot.row);
        lv_obj_remove_style_all(slot.more_btn);
        lv_obj_set_size(slot.more_btn, 40, 40);
        lv_obj_set_ext_click_area(slot.more_btn, 4);
        lv_obj_set_style_radius(slot.more_btn, 20, 0);
        lv_obj_set_style_bg_color(slot.more_btn, lv_color_hex(t.surface_hi), 0);
        lv_obj_set_style_bg_color(slot.more_btn, lv_color_hex(t.accent), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(slot.more_btn, LV_OPA_COVER, 0);
        lv_obj_align(slot.more_btn, LV_ALIGN_RIGHT_MID, -8, 0);
        lv_obj_add_flag(slot.more_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(slot.more_btn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(slot.more_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_user_data(slot.more_btn, &slot);

        lv_obj_t *chev = lv_label_create(slot.more_btn);
        lv_obj_set_style_text_font(chev, &font_icons, 0);
        lv_obj_set_style_text_color(chev, lv_color_hex(t.text_sub), 0);
        lv_label_set_text(chev, WI_CHEV_R);
        lv_obj_center(chev);

        lv_obj_add_event_cb(slot.more_btn, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenWifiList *>(lv_event_get_user_data(e));
            auto *btn = lv_event_get_current_target_obj(e);
            auto *clicked = static_cast<RowSlot *>(lv_obj_get_user_data(btn));
            if (self && clicked && !clicked->ssid.empty()) {
                self->open_slot_info(*clicked);
            }
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_set_user_data(slot.row, &slot);
        lv_obj_add_event_cb(slot.row, [](lv_event_t *e) {
            const auto code = lv_event_get_code(e);
            auto *self = static_cast<ScreenWifiList *>(lv_event_get_user_data(e));
            auto *row = lv_event_get_current_target_obj(e);
            auto *clicked = static_cast<RowSlot *>(lv_obj_get_user_data(row));
            if (!self || !clicked || clicked->ssid.empty()) return;

            if (code == LV_EVENT_LONG_PRESSED) {
                if (clicked->connected || clicked->saved) {
                    self->long_press_consumed_ = true;
                    self->open_slot_info(*clicked);
                }
                return;
            }
            if (code != LV_EVENT_SHORT_CLICKED) return;
            if (self->long_press_consumed_) {
                self->long_press_consumed_ = false;
                return;
            }
            if (!Display::get_instance().is_click_allowed() || self->connecting_) return;

            if (clicked->connected) {
                self->open_slot_info(*clicked);
            } else if (clicked->saved) {
                self->start_direct_connect(clicked->ssid);
            } else {
                Display::get_instance().open_wifi_editor(clicked->ssid);
            }
        }, LV_EVENT_ALL, this);
    }

    status_label_ = lv_label_create(root_);
    lv_obj_set_style_text_font(status_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(status_label_, lv_color_hex(t.text_sub), 0);
    lv_obj_align(status_label_, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_label_set_text(status_label_, "正在扫描...");
}

void ScreenWifiList::start_scan_animation()
{
    if (scan_anim_timer_ != nullptr) return;
    scan_dots_ = 0;
    scan_anim_timer_ = lv_timer_create([](lv_timer_t *timer) {
        auto *self = static_cast<ScreenWifiList *>(lv_timer_get_user_data(timer));
        if (!self || !self->status_label_) return;
        if (esp_timer_get_time() >= self->scan_deadline_us_) {
            self->stop_scan_animation();
            self->show_status("扫描超时");
            return;
        }
        static const char *kDots[] = {"正在扫描", "正在扫描.", "正在扫描..", "正在扫描..."};
        self->scan_dots_ = (self->scan_dots_ + 1) % 4;
        lv_label_set_text(self->status_label_, kDots[self->scan_dots_]);
    }, 350, this);
}

void ScreenWifiList::stop_scan_animation()
{
    if (scan_anim_timer_ != nullptr) {
        lv_timer_delete(scan_anim_timer_);
        scan_anim_timer_ = nullptr;
    }
}

void ScreenWifiList::stop_connect_timers()
{
    if (connect_timeout_timer_) {
        lv_timer_delete(connect_timeout_timer_);
        connect_timeout_timer_ = nullptr;
    }
    if (connect_done_timer_) {
        lv_timer_delete(connect_done_timer_);
        connect_done_timer_ = nullptr;
    }
}

void ScreenWifiList::close_connect_modal()
{
    if (connect_modal_) {
        lv_obj_delete(connect_modal_);
        connect_modal_ = nullptr;
    }
}

void ScreenWifiList::destroy_ui()
{
    close_connect_modal();
    if (root_ && init_screen_) {
        lv_screen_load(init_screen_);
    }
    if (root_) {
        lv_obj_delete(root_);
    }
    root_ = list_container_ = status_label_ = saved_header_ = nearby_header_ = nullptr;
    back_icon_ = scan_icon_ = title_ = nullptr;
    for (auto &slot : rows_) {
        slot.row = slot.name_label = slot.info_label = slot.more_btn = nullptr;
        slot.ssid.clear();
    }
}

void ScreenWifiList::show_status(const char *text)
{
    if (status_label_) {
        lv_label_set_text(status_label_, text);
    }
}

bool ScreenWifiList::find_saved_password(const std::string &ssid, std::string &out_password) const
{
    for (const auto &ap : saved_aps_) {
        if (ap.ssid == ssid) {
            out_password = ap.password;
            return true;
        }
    }
    return false;
}

void ScreenWifiList::refresh_saved_and_connected_async()
{
    if (!WifiHelper::is_available()) return;
    const auto generation = scan_request_;
    const auto request = generation->load();

    WifiHelper::call_function_async(WifiHelper::FunctionId::GetConnectedSsid,
    [this, generation, request](service::FunctionResult &&res) {
        std::string cur;
        if (res.success && res.has_data()) {
            cur = res.get_data<std::string>();
        }
        Display::get_instance().send_display_task([this, generation, request, cur = std::move(cur)]() {
            if (generation->load() != request) return;
            connected_ssid_ = cur;
            rebuild_list();
        });
    });

    WifiHelper::call_function_async(WifiHelper::FunctionId::GetConnectedAps,
    [this, generation, request](service::FunctionResult &&res) {
        std::vector<WifiHelper::ConnectApInfo> saved;
        if (res.success && res.has_data()) {
            (void)BROOKESIA_DESCRIBE_FROM_JSON(res.get_data<boost::json::array>(), saved);
        }
        Display::get_instance().send_display_task([this, generation, request, saved = std::move(saved)]() mutable {
            if (generation->load() != request) return;
            saved_aps_ = std::move(saved);
            rebuild_list();
        });
    });
}

void ScreenWifiList::request_scan(bool clear_existing)
{
    const auto generation = scan_request_;
    const auto request = ++*generation;
    scan_conn_.disconnect();
    scan_deadline_us_ = esp_timer_get_time() + 12000000;
    refresh_saved_and_connected_async();
    if (clear_existing) {
        has_cached_results_ = false;
        last_scan_aps_.clear();
        if (saved_header_) lv_obj_add_flag(saved_header_, LV_OBJ_FLAG_HIDDEN);
        if (nearby_header_) lv_obj_add_flag(nearby_header_, LV_OBJ_FLAG_HIDDEN);
        for (auto &slot : rows_) {
            if (slot.row) lv_obj_add_flag(slot.row, LV_OBJ_FLAG_HIDDEN);
            slot.ssid.clear();
        }
    }
    show_status("正在扫描");
    start_scan_animation();

    scan_conn_ = WifiHelper::subscribe_event(
        WifiHelper::EventId::ScanApInfosUpdated,
        [this, generation, request](const std::string &, const boost::json::array &aps) {
            if (generation->load() != request) return;
            std::vector<WifiHelper::ScanApInfo> parsed;
            parsed.reserve(std::min<size_t>(aps.size(), 24));
            for (const auto &item : aps) {
                WifiHelper::ScanApInfo info{};
                if (BROOKESIA_DESCRIBE_FROM_JSON(item, info) && !info.ssid.empty()) {
                    parsed.push_back(std::move(info));
                }
            }
            Display::get_instance().send_display_task([this, generation, request, parsed = std::move(parsed)]() {
                if (generation->load() == request && scan_anim_timer_ != nullptr) {
                    apply_scan_result(parsed);
                }
            });
        });

    const auto submitted = scan_conn_.connected() && WifiHelper::call_function_async(
        WifiHelper::FunctionId::TriggerScanStart, [this, generation, request](service::FunctionResult &&res) {
            if (res.success) return;
            Display::get_instance().send_display_task([this, generation, request]() {
                if (generation->load() != request || scan_anim_timer_ == nullptr) return;
                stop_scan_animation();
                show_status("扫描失败");
            });
        });
    if (!submitted) {
        stop_scan_animation();
        show_status("扫描失败");
    }
}

void ScreenWifiList::apply_scan_result(const std::vector<WifiHelper::ScanApInfo> &aps)
{
    if (!list_container_) return;
    stop_scan_animation();

    /* Deduplicate scanned SSIDs, keeping strongest RSSI */
    std::vector<WifiHelper::ScanApInfo> dedup;
    dedup.reserve(aps.size());
    for (const auto &ap : aps) {
        if (ap.ssid.empty()) continue;
        auto it = std::find_if(dedup.begin(), dedup.end(), [&](const auto &x) { return x.ssid == ap.ssid; });
        if (it == dedup.end()) {
            dedup.push_back(ap);
        } else if (ap.rssi > it->rssi) {
            *it = ap;
        }
    }
    last_scan_aps_ = std::move(dedup);
    rebuild_list();

    if (last_scan_aps_.empty()) {
        has_cached_results_ = false;
        show_status("未发现网络");
    } else {
        has_cached_results_ = true;
        char buf[48];
        snprintf(buf, sizeof(buf), "共 %u 个网络",
                 static_cast<unsigned>(std::min(last_scan_aps_.size(), kMaxRows)));
        show_status(buf);
    }
}

void ScreenWifiList::rebuild_list()
{
    if (!list_container_) return;

    auto is_saved_ssid = [this](const std::string &ssid) {
        return std::any_of(saved_aps_.begin(), saved_aps_.end(),
                           [&](const auto &ap) { return ap.ssid == ssid; });
    };

    std::vector<WifiHelper::ScanApInfo> saved_list;
    std::vector<WifiHelper::ScanApInfo> nearby_list;
    for (const auto &ap : last_scan_aps_) {
        if (ap.ssid == connected_ssid_ || is_saved_ssid(ap.ssid)) {
            saved_list.push_back(ap);
        } else {
            nearby_list.push_back(ap);
        }
    }

    /* Sort saved: currently connected first, then strongest RSSI */
    std::sort(saved_list.begin(), saved_list.end(), [this](const auto &a, const auto &b) {
        const bool ac = (a.ssid == connected_ssid_);
        const bool bc = (b.ssid == connected_ssid_);
        if (ac != bc) return ac;
        return a.rssi > b.rssi;
    });
    std::sort(nearby_list.begin(), nearby_list.end(), [](const auto &a, const auto &b) {
        return a.rssi > b.rssi;
    });

    size_t idx = 0;
    int32_t child_order = 0;

    if (!saved_list.empty() && saved_header_) {
        lv_obj_remove_flag(saved_header_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_to_index(saved_header_, child_order++);
        for (const auto &ap : saved_list) {
            if (idx >= kMaxRows) break;
            RowSlot &slot = rows_[idx++];
            slot.ssid = ap.ssid;
            slot.locked = ap.is_locked;
            slot.rssi = ap.rssi;
            slot.connected = (ap.ssid == connected_ssid_);
            slot.saved = slot.connected || is_saved_ssid(ap.ssid);
            update_row_slot(slot);
            lv_obj_remove_flag(slot.row, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_to_index(slot.row, child_order++);
        }
    } else if (saved_header_) {
        lv_obj_add_flag(saved_header_, LV_OBJ_FLAG_HIDDEN);
    }

    if (!nearby_list.empty() && idx < kMaxRows && nearby_header_) {
        lv_obj_remove_flag(nearby_header_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_to_index(nearby_header_, child_order++);
        for (const auto &ap : nearby_list) {
            if (idx >= kMaxRows) break;
            RowSlot &slot = rows_[idx++];
            slot.ssid = ap.ssid;
            slot.locked = ap.is_locked;
            slot.rssi = ap.rssi;
            slot.connected = false;
            slot.saved = false;
            update_row_slot(slot);
            lv_obj_remove_flag(slot.row, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_to_index(slot.row, child_order++);
        }
    } else if (nearby_header_) {
        lv_obj_add_flag(nearby_header_, LV_OBJ_FLAG_HIDDEN);
    }

    for (size_t i = idx; i < kMaxRows; ++i) {
        if (rows_[i].row) lv_obj_add_flag(rows_[i].row, LV_OBJ_FLAG_HIDDEN);
        rows_[i].ssid.clear();
    }
}

void ScreenWifiList::update_row_slot(RowSlot &slot)
{
    const auto &t = watch_ui::theme();
    const auto label = watch_ui::sanitize_text(slot.ssid, &font_ui_20);
    lv_label_set_text(slot.name_label, label.empty() ? "无线网络" : label.c_str());

    const bool show_more = slot.connected || slot.saved;
    lv_obj_set_width(slot.name_label, show_more ? (kCardW - 70) : (kCardW - 28));
    if (slot.more_btn) {
        if (show_more) lv_obj_remove_flag(slot.more_btn, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(slot.more_btn, LV_OBJ_FLAG_HIDDEN);
    }

    char meta[48];
    uint32_t meta_col = t.text_sub;
    if (slot.connected) {
        snprintf(meta, sizeof(meta), "已连接 · %d dBm", slot.rssi);
        meta_col = t.success;
    } else if (slot.saved) {
        snprintf(meta, sizeof(meta), "已保存 · %d dBm", slot.rssi);
        meta_col = t.accent;
    } else {
        snprintf(meta, sizeof(meta), "%s · %d dBm", slot.locked ? "加密" : "开放", slot.rssi);
        meta_col = slot.locked ? t.text_sub : t.success;
    }
    lv_label_set_text(slot.info_label, meta);
    lv_obj_set_style_text_color(slot.info_label, lv_color_hex(meta_col), 0);
    lv_obj_set_style_bg_color(slot.row, lv_color_hex(slot.connected ? t.surface_hi : t.surface), 0);
}

void ScreenWifiList::open_slot_info(const RowSlot &slot)
{
    Display::PendingWifiInfo info{};
    info.ssid = slot.ssid;
    info.is_connected = slot.connected;
    info.is_saved = slot.saved;
    info.locked = slot.locked;
    info.rssi = slot.rssi;
    Display::get_instance().open_wifi_info(info);
}

void ScreenWifiList::show_connect_modal(const char *title, const char *detail, bool failed)
{
    close_connect_modal();
    if (!root_) return;
    const auto &t = watch_ui::theme();

    connect_modal_ = lv_obj_create(root_);
    lv_obj_remove_style_all(connect_modal_);
    lv_obj_set_size(connect_modal_, 360, 360);
    lv_obj_set_style_bg_color(connect_modal_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(connect_modal_, LV_OPA_80, 0);
    lv_obj_add_flag(connect_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(connect_modal_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(connect_modal_);
    watch_ui::apply_theme_card(card, true, 22);
    lv_obj_set_size(card, 248, failed ? 174 : 136);
    lv_obj_center(card);

    lv_obj_t *ttl = lv_label_create(card);
    lv_obj_set_style_text_font(ttl, &font_ui_20, 0);
    lv_obj_set_style_text_color(ttl, lv_color_hex(failed ? t.danger : t.text), 0);
    lv_label_set_text(ttl, title);
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 18);

    lv_obj_t *sub = lv_label_create(card);
    lv_obj_set_width(sub, 212);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(sub, &font_ui_14, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(t.text_sub), 0);
    lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(sub, detail);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 54);

    if (failed) {
        lv_obj_t *cancel = watch_ui::create_solid_pill(card, "取消", t.surface, t.text, 94, 38);
        lv_obj_set_pos(cancel, 22, 118);
        lv_obj_add_flag(cancel, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(cancel, [](lv_event_t *e) {
            if (auto *self = static_cast<ScreenWifiList *>(lv_event_get_user_data(e))) {
                self->close_connect_modal();
            }
        }, LV_EVENT_CLICKED, this);

        lv_obj_t *pw_btn = watch_ui::create_solid_pill(card, "输入密码", t.accent, t.accent_fg, 108, 38);
        lv_obj_set_pos(pw_btn, 124, 118);
        lv_obj_add_flag(pw_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(pw_btn, [](lv_event_t *e) {
            if (auto *self = static_cast<ScreenWifiList *>(lv_event_get_user_data(e))) {
                std::string target = self->connecting_ssid_;
                self->close_connect_modal();
                if (!target.empty()) {
                    Display::get_instance().open_wifi_editor(target);
                }
            }
        }, LV_EVENT_CLICKED, this);
    }
}

void ScreenWifiList::start_direct_connect(const std::string &ssid)
{
    std::string saved_pw;
    if (!find_saved_password(ssid, saved_pw)) {
        Display::get_instance().open_wifi_editor(ssid);
        return;
    }

    connecting_ = true;
    waiting_disconnect_ = false;
    waiting_start_ = false;
    connecting_ssid_ = ssid;
    stop_connect_timers();

    const std::string clean_ssid = watch_ui::sanitize_text(ssid, &font_ui_14);
    show_connect_modal("正在连接...", clean_ssid.empty() ? "已保存网络" : clean_ssid.c_str(), false);

    connect_timeout_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenWifiList *>(lv_timer_get_user_data(tm));
        if (!self) return;
        self->connect_timeout_timer_ = nullptr;
        if (!self->active_ || !self->connecting_) return;
        self->connecting_ = false;
        self->waiting_disconnect_ = false;
        self->waiting_start_ = false;
        self->show_connect_modal("连接超时", "未能自动连上，请重新输入密码", true);
    }, 15000, this);
    lv_timer_set_repeat_count(connect_timeout_timer_, 1);

    WifiHelper::call_function_async(
        WifiHelper::FunctionId::SetConnectAp, ssid, saved_pw,
        [this, ssid](service::FunctionResult &&res) {
            if (!res.success) {
                Display::get_instance().send_display_task([this]() {
                    if (!active_ || !connecting_) return;
                    connecting_ = false;
                    stop_connect_timers();
                    show_connect_modal("连接失败", "读取配置失败，请重新输入密码", true);
                });
                return;
            }
            WifiHelper::call_function_async(
                WifiHelper::FunctionId::GetGeneralState,
                [this](service::FunctionResult &&st_res) {
                    WifiGeneralState st = WifiGeneralState::Started;
                    if (st_res.success && st_res.has_data()) {
                        (void)BROOKESIA_DESCRIBE_STR_TO_ENUM(st_res.get_data<std::string>(), st);
                    }
                    Display::get_instance().send_display_task([this, st]() {
                        if (!active_ || !connecting_) return;
                        if (st == WifiGeneralState::Connected || st == WifiGeneralState::Connecting) {
                            waiting_disconnect_ = true;
                            WifiHelper::call_function_async(
                                WifiHelper::FunctionId::TriggerGeneralAction,
                                BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Disconnect));
                        } else if (st == WifiGeneralState::Started) {
                            WifiHelper::call_function_async(
                                WifiHelper::FunctionId::TriggerGeneralAction,
                                BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Connect));
                        } else {
                            waiting_start_ = true;
                            WifiHelper::call_function_async(
                                WifiHelper::FunctionId::TriggerGeneralAction,
                                BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Start));
                        }
                    });
                });
        });
}

void ScreenWifiList::on_wifi_general_event(const std::string &general_event)
{
    if (!active_ || !connecting_) return;
    WifiGeneralEvent evt = WifiGeneralEvent::Max;
    if (!BROOKESIA_DESCRIBE_STR_TO_ENUM(general_event, evt)) return;

    if (evt == WifiGeneralEvent::Disconnected && waiting_disconnect_) {
        waiting_disconnect_ = false;
        WifiHelper::call_function_async(
            WifiHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Connect));
        return;
    }
    if (evt == WifiGeneralEvent::Started && waiting_start_) {
        waiting_start_ = false;
        WifiHelper::call_function_async(
            WifiHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Connect));
        return;
    }
    if (evt == WifiGeneralEvent::Connected) {
        connecting_ = false;
        waiting_disconnect_ = false;
        waiting_start_ = false;
        stop_connect_timers();
        connected_ssid_ = connecting_ssid_;
        rebuild_list();
        const std::string clean_ssid = watch_ui::sanitize_text(connecting_ssid_, &font_ui_14);
        show_connect_modal("Wi-Fi 已连接", clean_ssid.empty() ? "连接成功" : clean_ssid.c_str(), false);
        connect_done_timer_ = lv_timer_create([](lv_timer_t *tm) {
            auto *self = static_cast<ScreenWifiList *>(lv_timer_get_user_data(tm));
            if (!self) return;
            self->connect_done_timer_ = nullptr;
            self->close_connect_modal();
            self->refresh_saved_and_connected_async();
        }, 900, this);
        lv_timer_set_repeat_count(connect_done_timer_, 1);
    } else if (evt == WifiGeneralEvent::Disconnected) {
        connecting_ = false;
        waiting_start_ = false;
        stop_connect_timers();
        show_connect_modal("连接失败", "未完成热点连接，可重试或更新密码", true);
    }
}

void ScreenWifiList::dump_screenshot()
{
    dump_screen_jpeg("SHOTWL");
}
