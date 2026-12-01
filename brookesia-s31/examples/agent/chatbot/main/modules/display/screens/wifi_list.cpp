/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "wifi_list.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>

#include "esp_log.h"
#include "esp_timer.h"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_widgets.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;

using namespace esp_brookesia;
using WifiHelper = service::helper::Wifi;

namespace {
constexpr uint32_t C_BG = watch_ui::C_BG;
constexpr uint32_t C_CARD = watch_ui::C_SURFACE;
constexpr uint32_t C_BORDER = watch_ui::C_BORDER;
constexpr uint32_t C_TEXT = watch_ui::C_TEXT;
constexpr uint32_t C_DIM = watch_ui::C_SUB;
constexpr uint32_t C_BLUE = watch_ui::C_BLUE;
constexpr uint32_t C_GREEN = watch_ui::C_GREEN;

constexpr int kCardW = 282;
constexpr int kCardX = (360 - kCardW) / 2;
constexpr int kRowH = 54;

/* Temporary bring-up switch: dump the list and auto-open the first AP. */
#define UI_DEBUG_WIFI 0


void style_card(lv_obj_t *obj, uint32_t color, int radius)
{
    watch_ui::style_card(obj, color, radius, 0);
    watch_ui::attach_press_style(obj);
}

}  // namespace

ScreenWifiList::ScreenWifiList()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::WifiList))
{
    init_screen_ = lv_screen_active();
    build_ui();
}

ScreenWifiList::~ScreenWifiList()
{
    ++*scan_request_;
    scan_conn_.disconnect();
    stop_scan_animation();
    destroy_ui();
}

bool ScreenWifiList::on_enter(const std::string &, const std::string &)
{
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (root_ != nullptr) {
        watch_ui::apply_screen_bg(root_);
        if (!Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl)) {
            ESP_LOGE("ScreenWifiList", "Failed to activate LVGL display source");
        }
        lv_screen_load(root_);
        watch_ui::slide_in_x(list_container_, 24, 160);
    }
    /* Keep cached rows visible while refreshing in the background to avoid a blank flash. */
    request_scan(!has_cached_results_);
    return true;
}

bool ScreenWifiList::on_exit(const std::string &, const std::string &)
{
    ++*scan_request_;
    scan_conn_.disconnect();
    stop_scan_animation();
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
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(root_, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    /* back */
    lv_obj_t *back = lv_obj_create(root_);
    style_card(back, C_CARD, LV_RADIUS_CIRCLE);
    lv_obj_set_size(back, 38, 38);
    lv_obj_set_pos(back, 88, 40);
    lv_obj_add_event_cb(back, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action("ScrollRight");
        }
    }, LV_EVENT_SHORT_CLICKED, nullptr);
    lv_obj_t *back_icon = lv_label_create(back);
    lv_obj_set_style_text_font(back_icon, &font_icons, 0);
    lv_obj_set_style_text_color(back_icon, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(back_icon, WI_BACK);
    lv_obj_center(back_icon);

    /* rescan */
    lv_obj_t *scan = lv_obj_create(root_);
    style_card(scan, C_CARD, LV_RADIUS_CIRCLE);
    lv_obj_set_size(scan, 38, 38);
    lv_obj_align(scan, LV_ALIGN_TOP_RIGHT, -88, 40);
    lv_obj_add_event_cb(scan, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenWifiList *>(lv_event_get_user_data(e));
        if (self) {
            self->request_scan(true);
        }
    }, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_t *scan_icon = lv_label_create(scan);
    lv_obj_set_style_text_font(scan_icon, &font_icons, 0);
    lv_obj_set_style_text_color(scan_icon, lv_color_hex(C_BLUE), 0);
    lv_label_set_text(scan_icon, WI_REFRESH);
    lv_obj_center(scan_icon);

    /* title */
    lv_obj_t *title = lv_label_create(root_);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(C_TEXT), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 46);
    lv_label_set_text(title, "WLAN");

    /* list container (200px height = multiple of 4 rows for 64B DMA alignment) */
    list_container_ = lv_obj_create(root_);
    lv_obj_remove_style_all(list_container_);
    lv_obj_set_size(list_container_, kCardW, 200);
    lv_obj_set_pos(list_container_, kCardX, 82);
    lv_obj_set_style_bg_opa(list_container_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(list_container_, 0, 0);
    lv_obj_set_style_pad_row(list_container_, 8, 0);
    lv_obj_set_flex_flow(list_container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list_container_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list_container_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);
    lv_obj_add_event_cb(list_container_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL_END, nullptr);

    /* Pre-create row pool once: updates only mutate labels and hidden flags. */
    for (size_t i = 0; i < kMaxRows; ++i) {
        RowSlot &slot = rows_[i];
        slot.row = lv_obj_create(list_container_);
        style_card(slot.row, C_CARD, kRowH / 2);
        lv_obj_set_size(slot.row, kCardW, kRowH);
        lv_obj_set_style_pad_all(slot.row, 0, 0);
        lv_obj_add_flag(slot.row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(slot.row, LV_OBJ_FLAG_HIDDEN);

        slot.name_label = lv_label_create(slot.row);
        lv_obj_set_style_text_font(slot.name_label, &font_ui_20, 0);
        lv_obj_set_style_text_color(slot.name_label, lv_color_hex(C_TEXT), 0);
        lv_label_set_text(slot.name_label, "");
        lv_label_set_long_mode(slot.name_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_width(slot.name_label, kCardW - 110);
        lv_obj_align(slot.name_label, LV_ALIGN_LEFT_MID, 16, 0);

        slot.info_label = lv_label_create(slot.row);
        lv_obj_set_style_text_font(slot.info_label, &font_ui_14, 0);
        lv_obj_set_style_text_color(slot.info_label, lv_color_hex(C_DIM), 0);
        lv_label_set_text(slot.info_label, "");
        lv_obj_align(slot.info_label, LV_ALIGN_RIGHT_MID, -14, 0);

        lv_obj_add_event_cb(slot.row, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) {
                return;
            }
            auto *self = static_cast<ScreenWifiList *>(lv_event_get_user_data(e));
            auto *row = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            auto *clicked = static_cast<RowSlot *>(lv_obj_get_user_data(row));
            if (clicked == nullptr || clicked->ssid.empty()) {
                return;
            }
            const bool is_cur = self != nullptr && clicked->ssid == self->connected_ssid_;
            if (is_cur) {
                ESP_LOGI("ScreenWifiList", "show info for connected AP: %s", clicked->ssid.c_str());
                Display::get_instance().open_wifi_info(clicked->ssid);
            } else {
                ESP_LOGI("ScreenWifiList", "select AP: %s", clicked->ssid.c_str());
                Display::get_instance().open_wifi_editor(clicked->ssid);
            }
        }, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_set_user_data(slot.row, &slot);
    }

    status_label_ = lv_label_create(root_);
    lv_obj_set_style_text_font(status_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(status_label_, lv_color_hex(C_DIM), 0);
    lv_obj_align(status_label_, LV_ALIGN_BOTTOM_MID, 0, -22);
    lv_label_set_text(status_label_, "正在扫描...");
}

void ScreenWifiList::start_scan_animation()
{
    if (scan_anim_timer_ != nullptr) {
        return;
    }
    scan_dots_ = 0;
    scan_anim_timer_ = lv_timer_create([](lv_timer_t *timer) {
        auto *self = static_cast<ScreenWifiList *>(lv_timer_get_user_data(timer));
        if (self == nullptr || self->status_label_ == nullptr) {
            return;
        }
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

void ScreenWifiList::destroy_ui()
{
    if (root_ && init_screen_) {
        lv_screen_load(init_screen_);
    }
    if (root_) {
        lv_obj_delete(root_);
    }
    root_ = list_container_ = status_label_ = nullptr;
    for (auto &slot : rows_) {
        slot.row = nullptr;
        slot.name_label = nullptr;
        slot.info_label = nullptr;
        slot.ssid.clear();
    }
}

void ScreenWifiList::show_status(const char *text)
{
    if (status_label_) {
        lv_label_set_text(status_label_, text);
    }
}

void ScreenWifiList::refresh_connected_ssid_async()
{
    if (!WifiHelper::is_available()) {
        return;
    }
    const auto generation = scan_request_;
    const auto request = generation->load();
    WifiHelper::call_function_async(WifiHelper::FunctionId::GetConnectedSsid,
    [this, generation, request](service::FunctionResult && res) {
        std::string cur;
        if (res.success && res.has_data()) {
            cur = res.get_data<std::string>();
        }
        Display::get_instance().send_display_task([this, generation, request, cur = std::move(cur)]() {
            if (generation->load() != request) return;
            connected_ssid_ = cur;
            for (auto &slot : rows_) {
                if (!slot.ssid.empty()) update_scan_row(slot);
            }
        });
    });
}

void ScreenWifiList::request_scan(bool clear_existing)
{
    const auto generation = scan_request_;
    const auto request = ++*generation;
    scan_conn_.disconnect();
    scan_deadline_us_ = esp_timer_get_time() + 12000000;
    refresh_connected_ssid_async();
    if (clear_existing) {
        has_cached_results_ = false;
        for (auto &slot : rows_) {
            if (slot.row != nullptr) {
                lv_obj_add_flag(slot.row, LV_OBJ_FLAG_HIDDEN);
            }
            slot.ssid.clear();
        }
    }
    show_status("正在扫描");
    start_scan_animation();

    scan_conn_ = WifiHelper::subscribe_event(
                          WifiHelper::EventId::ScanApInfosUpdated,
        [this, generation, request](const std::string &event_name, const boost::json::array &aps) {
            (void)event_name;
            ESP_LOGI("ScreenWifiList", "scan result: %u APs", (unsigned)aps.size());
            if (generation->load() != request) {
                return;
            }
            std::vector<WifiHelper::ScanApInfo> parsed;
            parsed.reserve(std::min(aps.size(), kMaxRows));
            for (const auto &item : aps) {
                WifiHelper::ScanApInfo info;
                if (BROOKESIA_DESCRIBE_FROM_JSON(item, info) && !info.ssid.empty()) {
                    parsed.push_back(std::move(info));
                    if (parsed.size() == kMaxRows) break;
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
    if (list_container_ == nullptr) {
        return;
    }

    stop_scan_animation();
    size_t shown = 0;

    for (const auto &ap : aps) {
        if (ap.ssid.empty()) {
            continue;
        }
        if (shown >= kMaxRows) {
            break;
        }

        RowSlot &slot = rows_[shown];
        if (slot.row == nullptr) {
            break;
        }

        if (slot.ssid != ap.ssid) {
            slot.ssid = ap.ssid;
            const auto label = watch_ui::sanitize_text(slot.ssid, &font_ui_14);
            lv_label_set_text(slot.name_label, label.empty() ? "无线网络" : label.c_str());
        }

        slot.locked = ap.is_locked;
        slot.rssi = ap.rssi;
        update_scan_row(slot);
        lv_obj_remove_flag(slot.row, LV_OBJ_FLAG_HIDDEN);
        shown++;
    }

    for (size_t i = shown; i < kMaxRows; ++i) {
        if (rows_[i].row != nullptr) {
            lv_obj_add_flag(rows_[i].row, LV_OBJ_FLAG_HIDDEN);
        }
        rows_[i].ssid.clear();
    }

    if (shown == 0) {
        has_cached_results_ = false;
        show_status("未发现网络");
#if UI_DEBUG_WIFI
        lv_timer_create([](lv_timer_t *tm) {
            lv_timer_delete(tm);
            ESP_LOGW("ScreenWifiList", "debug: no AP found, stay here");
        }, 1500, nullptr);
#endif
    } else {
        has_cached_results_ = true;
        char buf[64];
        snprintf(buf, sizeof(buf), "共 %u 个网络", static_cast<unsigned>(shown));
#if UI_DEBUG_WIFI
        static bool nav_scheduled = false;
        if (!nav_scheduled) {
            nav_scheduled = true;
            lv_timer_create([](lv_timer_t *tm) {
                lv_timer_delete(tm);
                Display::get_instance().open_wifi_editor("汤臣一品");
            }, 5000, nullptr);
        }
#endif
        show_status(buf);
    }
}

void ScreenWifiList::update_scan_row(RowSlot &slot)
{
    const bool connected = slot.ssid == connected_ssid_;
    char meta[48];
    if (connected) {
        snprintf(meta, sizeof(meta), "已连接");
    } else {
        snprintf(meta, sizeof(meta), "%s %d", slot.locked ? "加密" : "开放", slot.rssi);
    }
    lv_label_set_text(slot.info_label, meta);
    lv_obj_set_style_bg_color(slot.row, lv_color_hex(connected ? watch_ui::C_SURFACE_HI : C_CARD), 0);
    lv_obj_set_style_text_color(slot.info_label,
                               lv_color_hex(connected ? C_TEXT : (slot.locked ? C_DIM : C_GREEN)), 0);
}

void ScreenWifiList::dump_screenshot()
{
    dump_screen_jpeg("SHOTWL");
}
