/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "esp_heap_caps.h"
#include "modules/general_services.hpp"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_chip_info.h"
#include "esp_idf_version.h"
#include "mbedtls/base64.h"

#include "boost/format.hpp"
#include "private/utils.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/web/web_console.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/storage/storage_manager.hpp"
#include "modules/wifi_provisioning.hpp"
#include "brookesia/service_helper.hpp"
#include "brookesia/hal_interface/interfaces/audio/codec_player.hpp"
#include "brookesia/hal_interface/interfaces/display/backlight.hpp"
#include "settings.hpp"

using namespace esp_brookesia;
using AgentHelper = service::helper::AgentManager;
using WifiHelper = service::helper::Wifi;
using DeviceHelper = service::helper::Device;
using DisplayHelper = service::helper::Display;
using AudioPlaybackHelper = service::helper::AudioPlayback;
using BtHelper = service::helper::Bt;
using BtSpeakerHelper = service::helper::BtSpeaker;

#define UI_DEBUG_SHOT 0

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern const lv_font_t font_vocat_settings_medium;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;

namespace {

constexpr const char *TAG = "ScreenSettings";

/* ---- palette (Huawei HarmonyOS Watch OLED theme) ---- */
constexpr uint32_t C_BG = watch_ui::C_BG;
constexpr uint32_t C_CARD = watch_ui::C_SURFACE;
constexpr uint32_t C_CARD_HI = watch_ui::C_SURFACE_HI;
constexpr uint32_t C_BORDER = watch_ui::C_BORDER;
constexpr uint32_t C_TEXT = 0xFFFFFF;
constexpr uint32_t C_DIM = 0xB8C6D6;
constexpr uint32_t C_SEP = watch_ui::C_BORDER;
constexpr uint32_t C_BLUE = watch_ui::C_BLUE;
constexpr uint32_t C_CYAN = watch_ui::C_CYAN;
constexpr uint32_t C_GREEN = watch_ui::C_GREEN;
constexpr uint32_t C_ORANGE = watch_ui::C_AMBER;
constexpr uint32_t C_PURPLE = watch_ui::C_PURPLE;

constexpr int SCR_W = 360;
constexpr int SCR_H = 360;
constexpr int COL_X = 48;
constexpr int COL_W = 264;
constexpr int ROW_H = 60;
constexpr int CARD_R = 20;
constexpr int ICON_D = 34;

/* Segoe MDL2 Assets codepoints (font_icons) */
#define ICON_WIFI      "\xEE\x9C\x81"
#define ICON_BT        "\xEE\x9C\x82"
#define ICON_DISPLAY   "\xEE\x9C\x86"
#define ICON_SOUND     "\xEE\x9D\xA7"
#define ICON_INFO      "\xEE\xA5\x86"
#define ICON_POWER     "\xEE\x9F\xA8"
#define ICON_CHEV_R    "\xEE\x9D\xAC"
#define ICON_CHEV_L    "\xEE\x9D\xAB"
#define ICON_PLUS      "\xEE\x9C\x90"
#define ICON_MINUS     "\xEE\x9C\xB8"

constexpr uint8_t VOLUME_MAX = 100;
constexpr uint8_t VOLUME_MIN = 0;
constexpr uint8_t BRIGHTNESS_MAX = 100;
constexpr uint8_t BRIGHTNESS_MIN = 0;

inline lv_color_t col(uint32_t hex)
{
    return lv_color_hex(hex);
}

inline void set_label_if_changed(lv_obj_t *lbl, const char *txt)
{
    if (!lbl || !txt) return;
    if (std::strcmp(lv_label_get_text(lbl), txt) != 0) {
        lv_label_set_text(lbl, txt);
    }
}

inline uint32_t icon_fg_for_tint(uint32_t tint)
{
    return (tint == C_ORANGE || tint == C_CYAN) ? 0x0A1018 : 0xFFFFFF;
}

void style_reset(lv_obj_t *obj)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

} // namespace

/* ======================= construction ======================= */

ScreenSettings::ScreenSettings():
    StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings))
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    init_screen_ = lv_screen_active();
    BROOKESIA_CHECK_NULL_EXIT(init_screen_, "Failed to get active screen");

    auto get_device_capabilities_result = DeviceHelper::call_function_sync<boost::json::array>(
            DeviceHelper::FunctionId::GetCapabilities
                                          );
    BROOKESIA_CHECK_FALSE_EXIT(
        get_device_capabilities_result, "Failed to get device capabilities: %1%", get_device_capabilities_result.error()
    );
    DeviceHelper::Capabilities device_capabilities;
    auto convert_result = BROOKESIA_DESCRIBE_FROM_JSON(get_device_capabilities_result.value(), device_capabilities);
    BROOKESIA_CHECK_FALSE_EXIT(convert_result, "Failed to convert device capabilities");
    auto has_capability = [&device_capabilities](std::string_view interface_name) {
        for (const auto &device : device_capabilities) {
            for (const auto &interface : device.interfaces) {
                if (interface.type_name == interface_name) {
                    return true;
                }
            }
        }
        return false;
    };

    is_bluetooth_available_ = BtHelper::is_available();
    if (has_capability(hal::display::BacklightIface::NAME)) {
        is_backlight_available_ = true;
    }
    if (has_capability(hal::audio::CodecPlayerIface::NAME)) {
        is_volume_available_ = true;
    }

    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() { apply_theme_styles(); });

    BROOKESIA_CHECK_FALSE_EXECUTE(init_wifi(), {}, {
        BROOKESIA_LOGE("Failed to init wifi");
    });
    BROOKESIA_CHECK_FALSE_EXECUTE(init_brightness(), {}, {
        BROOKESIA_LOGE("Failed to init brightness");
    });
    BROOKESIA_CHECK_FALSE_EXECUTE(init_volume(), {}, {
        BROOKESIA_LOGE("Failed to init volume");
    });
    BROOKESIA_CHECK_FALSE_EXECUTE(init_bluetooth(), {}, {
        BROOKESIA_LOGE("Failed to init bluetooth");
    });
    BROOKESIA_CHECK_FALSE_EXECUTE(init_agent(), {}, {
        BROOKESIA_LOGE("Failed to init agent");
    });
    BROOKESIA_CHECK_FALSE_EXECUTE(init_reset(), {}, {
        BROOKESIA_LOGE("Failed to init reset");
    });

    refresh_value_labels();
}

ScreenSettings::~ScreenSettings()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    brightness_changed_connection_.disconnect();
    volume_changed_connection_.disconnect();
    agent_general_event_connection_.disconnect();
    for (auto &connection : service_connections_) {
        connection.disconnect();
    }
    service_connections_.clear();

    destroy_ui();
}

bool ScreenSettings::owns_drag_at(const lv_point_t &point) const
{
    if (current_page_ == Page::BtName) {
        return true;
    }
    auto *slider = current_page_ == Page::Sound ? slider_sound_ :
                   current_page_ == Page::Display ? slider_display_ : nullptr;
    return slider && lv_obj_hit_test(slider, &point);
}

bool ScreenSettings::on_enter(const std::string &from_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGI("Entering '%1%' from '%2%' with action '%3%'", get_name(), from_state, action);

    const Page start_page = pending_direct_page_;
    pending_direct_page_ = Page::Main;
    direct_return_mode_ = (start_page != Page::Main);
    show_page(start_page, false);
    /* Switch the source before the page is shown, same reason as ScreenLauncher::on_enter. */
    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl), false,
        "Failed to activate LVGL display source"
    );
    lv_screen_load(root_);

    if (refresh_timer_ == nullptr) {
        refresh_timer_ = lv_timer_create([](lv_timer_t * timer) {
            auto *self = static_cast<ScreenSettings *>(lv_timer_get_user_data(timer));
            if (self != nullptr && !Display::get_instance().is_interaction_busy() &&
                !(self->main_list_ && lv_obj_is_scrolling(self->main_list_))) {
                self->refresh_cloud_and_about();
            }
        }, 1000, this);
    }

#if UI_DEBUG_SHOT
    auto *shot_timer = lv_timer_create([](lv_timer_t * timer) {
        auto *self = static_cast<ScreenSettings *>(lv_timer_get_user_data(timer));
        if (self) {
            self->dump_screenshot();
        }
    }, 2000, this);
    lv_timer_set_repeat_count(shot_timer, 1);
#endif

    refresh_wifi_state();
    refresh_bluetooth_state();
    if (start_page == Page::Cloud) {
        if (!watch_cloud::CloudClient::get_instance().snapshot().connected) {
            watch_cloud::CloudClient::get_instance().reconnect_now();
        }
        refresh_cloud_and_about();
    }
    BROOKESIA_CHECK_FALSE_EXECUTE(enter_process_brightness(), {}, {
        BROOKESIA_LOGE("Failed to process brightness");
    });
    BROOKESIA_CHECK_FALSE_EXECUTE(enter_process_volume(), {}, {
        BROOKESIA_LOGE("Failed to process volume");
    });
    BROOKESIA_CHECK_FALSE_EXECUTE(enter_process_agent(), {}, {
        BROOKESIA_LOGE("Failed to enter process agent");
    });

    return true;
}

bool ScreenSettings::on_exit(const std::string &to_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGI("Exiting '%1%' to '%2%' with action '%3%'", get_name(), to_state, action);

    close_lan_pairing();
    close_monitor_confirmation();
    if (refresh_timer_ != nullptr) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }

    lv_screen_load(init_screen_);

    BROOKESIA_CHECK_FALSE_EXECUTE(exit_process_agent(), {}, {
        BROOKESIA_LOGE("Failed to exit process agent");
    });

    return true;
}

void ScreenSettings::request_direct_bluetooth_page()
{
    pending_direct_page_ = Page::Bluetooth;
}

void ScreenSettings::request_direct_cloud_page()
{
    pending_direct_page_ = Page::Cloud;
}

void ScreenSettings::request_direct_monitor_page()
{
    pending_direct_page_ = Page::Monitor;
}

void ScreenSettings::open_binding_or_update(bool binding, bool already_in_settings)
{
    const Page page = binding ? Page::XiaoZhi : Page::Ota;
    if (already_in_settings) show_page(page);
    else pending_direct_page_ = page;
}

bool ScreenSettings::is_subpage_open() const
{
    return lan_pair_open_.load() || (cloud_unbind_overlay_ != nullptr) || (monitor_confirmation_ != nullptr) ||
           (current_page_ == Page::BtName) ||
           (!direct_return_mode_ && current_page_ != Page::Main);
}

bool ScreenSettings::handle_back()
{
    if (monitor_confirmation_) {
        close_monitor_confirmation();
        return true;
    }
    if (lan_pair_overlay_) {
        close_lan_pairing();
        return true;
    }
    if (cloud_unbind_overlay_) {
        close_unbind_confirmation();
        return true;
    }
    if (current_page_ == Page::BtName) {
        show_page(Page::Bluetooth);
        return true;
    }
    if (direct_return_mode_) {
        return false;
    }
    if (current_page_ != Page::Main) {
        BROOKESIA_LOGI("Settings: sub page back -> Page::Main");
        show_page(Page::Main);
        return true;
    }
    return false;
}

void ScreenSettings::close_unbind_confirmation()
{
    if (!cloud_unbind_overlay_) return;
    lv_obj_delete(cloud_unbind_overlay_);
    cloud_unbind_overlay_ = nullptr;
}

void ScreenSettings::close_monitor_confirmation()
{
    if (!monitor_confirmation_) return;
    lv_obj_delete(monitor_confirmation_);
    monitor_confirmation_ = nullptr;
}

void ScreenSettings::show_monitor_confirmation()
{
    if (monitor_confirmation_) return;
    const auto &theme = watch_ui::theme();
    auto *overlay = monitor_confirmation_ = lv_obj_create(root_);
    style_reset(overlay);
    lv_obj_set_size(overlay, SCR_W, SCR_H);
    lv_obj_center(overlay);
    lv_obj_set_style_bg_color(overlay, col(theme.bg), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);

    auto *card = lv_obj_create(overlay);
    watch_ui::style_card(card, theme.surface, 25, 0);
    lv_obj_set_size(card, 252, 174);
    lv_obj_center(card);
    auto *title = lv_label_create(card);
    lv_label_set_text(title, "允许远程监控？");
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, col(theme.text), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 21);
    auto *detail = lv_label_create(card);
    lv_label_set_text(detail, "绑定账号可远程查看画面\n每次开始时喵伴都会提示");
    lv_obj_set_style_text_font(detail, &font_ui_14, 0);
    lv_obj_set_style_text_color(detail, col(theme.text_sub), 0);
    lv_obj_set_style_text_align(detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(detail, LV_ALIGN_TOP_MID, 0, 58);

    auto *cancel = watch_ui::create_solid_pill(card, "取消", theme.surface_hi, theme.text, 94, 44);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_MID, -53, -15);
    lv_obj_add_event_cb(cancel, [](lv_event_t *e) {
        static_cast<ScreenSettings *>(lv_event_get_user_data(e))->close_monitor_confirmation();
    }, LV_EVENT_SHORT_CLICKED, this);
    auto *allow = watch_ui::create_solid_pill(card, "允许", theme.accent, theme.accent_fg, 94, 44);
    lv_obj_align(allow, LV_ALIGN_BOTTOM_MID, 53, -15);
    lv_obj_add_event_cb(allow, [](lv_event_t *e) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(e));
        self->close_monitor_confirmation();
        watch_cloud::CloudClient::get_instance().set_monitoring_allowed(true);
        self->refresh_cloud_and_about();
    }, LV_EVENT_SHORT_CLICKED, this);
    watch_ui::slide_in_y(card, 10, 130);
}

void ScreenSettings::show_unbind_confirmation(int32_t generation)
{
    if (cloud_unbind_overlay_) return;
    cloud_unbind_generation_ = generation;
    const auto &theme = watch_ui::theme();
    auto *overlay = cloud_unbind_overlay_ = lv_obj_create(page_cloud_);
    style_reset(overlay);
    lv_obj_set_size(overlay, SCR_W, SCR_H);
    lv_obj_center(overlay);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);

    auto *card = lv_obj_create(overlay);
    style_reset(card);
    lv_obj_set_size(card, 244, 165);
    watch_ui::apply_solid_accent_card(card, false, 22);
    lv_obj_set_style_bg_color(card, col(theme.surface), 0);
    lv_obj_center(card);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    auto *title = lv_label_create(card);
    lv_label_set_text(title, "解除云端绑定？");
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, col(theme.text), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 18);
    auto *detail = lv_label_create(card);
    lv_label_set_text(detail, "确认后，当前账号将无法\n远程管理这台设备");
    lv_obj_set_style_text_font(detail, &font_ui_14, 0);
    lv_obj_set_style_text_color(detail, col(theme.text_sub), 0);
    lv_obj_set_style_text_align(detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(detail, LV_ALIGN_TOP_MID, 0, 56);

    auto *cancel = watch_ui::create_solid_pill(card, "取消", theme.surface_hi, theme.text, 96, 43);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_MID, -51, -11);
    lv_obj_add_event_cb(cancel, [](lv_event_t *e) {
        static_cast<ScreenSettings *>(lv_event_get_user_data(e))->close_unbind_confirmation();
    }, LV_EVENT_CLICKED, this);
    auto *confirm = watch_ui::create_solid_pill(card, "确认解绑", theme.danger, 0xffffff, 96, 43);
    lv_obj_align(confirm, LV_ALIGN_BOTTOM_MID, 51, -11);
    lv_obj_add_event_cb(confirm, [](lv_event_t *e) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(e));
        self->close_unbind_confirmation();
        watch_cloud::CloudClient::get_instance().request_local_unbind(self->cloud_unbind_generation_);
        self->refresh_cloud_and_about();
    }, LV_EVENT_CLICKED, this);
}

void ScreenSettings::show_lan_pairing(bool remote)
{
    if (lan_pair_overlay_) return;
    const auto &theme = watch_ui::theme();
    lan_pair_remote_ = remote;
    auto *overlay = lan_pair_overlay_ = lv_obj_create(remote ? lv_layer_top() : page_main_);
    style_reset(overlay);
    lv_obj_set_size(overlay, SCR_W, SCR_H);
    lv_obj_center(overlay);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);

    auto *card = lv_obj_create(overlay);
    style_reset(card);
    lv_obj_set_size(card, 232, 216);
    watch_ui::apply_solid_accent_card(card, false, 22);
    lv_obj_set_style_bg_color(card, col(theme.surface), 0);
    lv_obj_center(card);
    auto label = [card](lv_font_t *font, uint32_t color, int y) {
        auto *obj = lv_label_create(card);
        lv_obj_set_width(obj, 208);
        lv_label_set_long_mode(obj, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(obj, font, 0);
        lv_obj_set_style_text_color(obj, col(color), 0);
        lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(obj, LV_ALIGN_TOP_MID, 0, y);
        return obj;
    };
    lv_label_set_text(label(&font_ui_20, theme.text, 17), "局域网管理");
    lan_pair_address_ = label(&font_ui_14, theme.text_sub, 50);
    lan_pair_code_ = label(&font_ui_28, theme.text, 77);
    lv_obj_set_style_text_letter_space(lan_pair_code_, 4, 0);
    lan_pair_hint_ = label(&font_ui_14, theme.text_sub, 122);

    auto *close = watch_ui::create_solid_pill(card, "关闭", theme.surface_hi, theme.text, 92, 43);
    lv_obj_align(close, LV_ALIGN_BOTTOM_MID, -50, -12);
    lv_obj_add_event_cb(close, [](lv_event_t *e) {
        static_cast<ScreenSettings *>(lv_event_get_user_data(e))->close_lan_pairing();
    }, LV_EVENT_SHORT_CLICKED, this);
    lan_pair_refresh_ = watch_ui::create_solid_pill(card, "换新码", theme.accent, theme.accent_fg, 92, 43);
    lv_obj_align(lan_pair_refresh_, LV_ALIGN_BOTTOM_MID, 50, -12);
    lv_obj_add_event_cb(lan_pair_refresh_, [](lv_event_t *e) {
        static_cast<ScreenSettings *>(lv_event_get_user_data(e))->refresh_lan_pairing(true);
    }, LV_EVENT_SHORT_CLICKED, this);
    lan_pair_open_.store(true);
    refresh_lan_pairing(true);
    if (!lan_pair_overlay_) return;
    lan_pair_timer_ = lv_timer_create([](lv_timer_t *timer) {
        static_cast<ScreenSettings *>(lv_timer_get_user_data(timer))->refresh_lan_pairing();
    }, 1000, this);
    if (remote) {
        Display::get_instance().force_lvgl_overlay(true);
        ESP_LOGI(TAG, "LAN pairing prompt opened from browser");
    }
}

void ScreenSettings::refresh_lan_pairing(bool new_code)
{
    if (!lan_pair_overlay_) return;
    const auto ip = web::WebConsole::current_ip();
    if (ip != lan_pair_ip_) lan_pair_value_.clear();
    if (new_code && !ip.empty()) lan_pair_value_ = web::WebConsole::begin_pairing();
    lan_pair_ip_ = ip;
    const int seconds = web::WebConsole::pairing_seconds_left(lan_pair_value_);
    if (lan_pair_remote_ && (!seconds || watch_intercom::overlay_visible())) {
        close_lan_pairing();
        return;
    }
    const auto address = ip.empty() ? std::string("请先连接 Wi-Fi") : "http://" + ip;
    const auto code = seconds > 0 ? lan_pair_value_ : "------";
    const auto hint = ip.empty() ? std::string("请将手机或电脑连到同一个 Wi-Fi") :
                      seconds > 0 ? "一次性配对码 · " + std::to_string(seconds) + " 秒" :
                      "配对码已失效，可点击换新码";
    if (address != lv_label_get_text(lan_pair_address_)) lv_label_set_text(lan_pair_address_, address.c_str());
    if (code != lv_label_get_text(lan_pair_code_)) lv_label_set_text(lan_pair_code_, code.c_str());
    if (hint != lv_label_get_text(lan_pair_hint_)) lv_label_set_text(lan_pair_hint_, hint.c_str());
    if (ip.empty()) lv_obj_add_state(lan_pair_refresh_, LV_STATE_DISABLED);
    else lv_obj_remove_state(lan_pair_refresh_, LV_STATE_DISABLED);
}

void ScreenSettings::close_lan_pairing()
{
    if (!lan_pair_overlay_) return;
    lan_pair_open_.store(false);
    if (lan_pair_timer_) {
        lv_timer_delete(lan_pair_timer_);
        lan_pair_timer_ = nullptr;
    }
    lv_obj_delete(lan_pair_overlay_);
    lan_pair_overlay_ = lan_pair_address_ = lan_pair_code_ = lan_pair_hint_ = lan_pair_refresh_ = nullptr;
    lan_pair_ip_.clear();
    lan_pair_value_.clear();
    if (lan_pair_remote_) {
        lan_pair_remote_ = false;
        Display::get_instance().force_lvgl_overlay(false);
    }
}

/* ======================= UI building ======================= */

lv_obj_t *ScreenSettings::create_page(lv_obj_t *parent)
{
    auto *page = lv_obj_create(parent);
    style_reset(page);
    lv_obj_set_size(page, SCR_W, SCR_H);
    lv_obj_set_pos(page, 0, 0);
    watch_ui::apply_screen_bg(page);
    lv_obj_add_flag(page, LV_OBJ_FLAG_HIDDEN);
    /* allow vertical scrolling for the round screen */
    lv_obj_add_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(page, LV_SCROLLBAR_MODE_OFF);
    themed_pages_.push_back(page);
    return page;
}

lv_obj_t *ScreenSettings::create_group_title(lv_obj_t *parent, const char *text)
{
    auto *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, col(0x9CB0C4), 0);
    lv_obj_set_style_text_font(label, &font_ui_14, 0);
    lv_obj_set_width(label, COL_W);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_pad_left(label, 14, 0);
    lv_obj_set_style_pad_top(label, 10, 0);
    lv_obj_set_style_pad_bottom(label, 2, 0);
    return label;
}

lv_obj_t *ScreenSettings::create_card(lv_obj_t *parent)
{
    auto *card = lv_obj_create(parent);
    style_reset(card);
    lv_obj_set_size(card, COL_W, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(card, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(card, 8, 0);
    return card;
}

lv_obj_t *ScreenSettings::create_row(lv_obj_t *parent, const char *symbol, const char *text, uint32_t tint,
                                     lv_event_cb_t cb, void *user_data, lv_obj_t **value_label, const lv_font_t *title_font)
{
    const auto &t = watch_ui::theme();
    lv_obj_t *row = lv_obj_create(parent);
    watch_ui::apply_theme_card(row, false, CARD_R);
    watch_ui::apply_theme_press(row);
    lv_obj_set_size(row, COL_W, ROW_H);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);
    if (cb) {
        lv_obj_add_event_cb(row, cb, LV_EVENT_SHORT_CLICKED, user_data);
    }
    themed_rows_.push_back(row);

    /* Solid LV_OPA_COVER icon disc (zero software alpha blend during scroll, 60 FPS safe) */
    auto *badge = lv_obj_create(row);
    style_reset(badge);
    lv_obj_set_size(badge, ICON_D, ICON_D);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, col(tint), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_align(badge, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);

    auto *icon = lv_label_create(badge);
    lv_label_set_text(icon, symbol);
    lv_obj_set_style_text_color(icon, col(icon_fg_for_tint(tint)), 0);
    lv_obj_set_style_text_font(icon, &font_icons, 0);
    lv_obj_center(icon);

    auto *label = lv_label_create(row);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, col(t.text), 0);
    lv_obj_set_style_text_font(label, title_font ? title_font : &font_vocat_settings_medium, 0);
    lv_obj_set_width(label, value_label ? 128 : 178);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_align(label, LV_ALIGN_LEFT_MID, 56, 0);
    themed_row_titles_.push_back(label);

    auto *value = lv_label_create(row);
    lv_label_set_text(value, "");
    lv_obj_set_width(value, 82);
    lv_label_set_long_mode(value, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(value, col(0xC8D6E5), 0);
    lv_obj_set_style_text_font(value, &font_ui_14, 0);
    lv_obj_align(value, LV_ALIGN_RIGHT_MID, cb ? -26 : -12, 0);
    if (value_label) {
        *value_label = value;
    }

    if (cb) {
        auto *chev = lv_label_create(row);
        lv_label_set_text(chev, ICON_CHEV_R);
        lv_obj_set_style_text_color(chev, col(0x8FA3B8), 0);
        lv_obj_set_style_text_font(chev, &font_icons, 0);
        lv_obj_align(chev, LV_ALIGN_RIGHT_MID, -10, 0);
    }

    return row;
}

lv_obj_t *ScreenSettings::create_separator(lv_obj_t *parent)
{
    (void)parent;
    /* Separated Ocean Blue capsules use pad_row spacing; no inner divider line needed. */
    return nullptr;
}

lv_obj_t *ScreenSettings::create_sub_header(lv_obj_t *parent, const char *title)
{
    auto *header = lv_obj_create(parent);
    style_reset(header);
    lv_obj_set_size(header, SCR_W, 88);

    auto *back = lv_obj_create(header);
    style_reset(back);
    lv_obj_set_size(back, 48, 48);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, col(watch_ui::theme().surface), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 77, 38);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            if (self->direct_return_mode_) {
                Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollRight));
            } else {
                self->show_page(Page::Main);
            }
        }
    }, LV_EVENT_CLICKED, this);

    auto *back_icon = lv_label_create(back);
    lv_label_set_text(back_icon, ICON_CHEV_L);
    lv_obj_set_style_text_color(back_icon, col(C_TEXT), 0);
    lv_obj_set_style_text_font(back_icon, &font_icons, 0);
    lv_obj_center(back_icon);

    auto *label = lv_label_create(header);
    lv_label_set_text(label, title);
    lv_obj_set_style_text_color(label, col(C_TEXT), 0);
    lv_obj_set_style_text_font(label, &font_ui_20, 0);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 50);

    return header;
}

lv_obj_t *ScreenSettings::create_slider_page(lv_obj_t *parent, const char *title, uint32_t tint, const char *symbol,
        lv_obj_t **value_label, lv_obj_t **minus_btn, lv_obj_t **plus_btn)
{
    create_sub_header(parent, title);

    auto *value = lv_label_create(parent);
    lv_label_set_text(value, "0");
    lv_obj_set_style_text_color(value, col(C_TEXT), 0);
    lv_obj_set_style_text_font(value, &font_ui_28, 0);
    lv_obj_align(value, LV_ALIGN_TOP_MID, 0, 120);
    if (value_label) {
        *value_label = value;
    }

    auto *slider = lv_slider_create(parent);
    lv_obj_set_size(slider, 220, 8);
    lv_obj_align(slider, LV_ALIGN_TOP_MID, 0, 176);
    lv_slider_set_range(slider, 0, 100);
    lv_obj_set_style_bg_color(slider, col(watch_ui::C_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, col(tint), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, col(C_TEXT), LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, 0, LV_PART_KNOB);

    auto make_btn = [&](int dx, const char *sym) -> lv_obj_t * {
        auto *btn = lv_obj_create(parent);
        style_reset(btn);
        lv_obj_set_size(btn, 52, 52);
        lv_obj_set_style_radius(btn, 26, 0);
        lv_obj_set_style_bg_color(btn, col(C_CARD), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(btn, col(C_CARD_HI), LV_STATE_PRESSED);
        lv_obj_align(btn, LV_ALIGN_TOP_MID, dx, 236);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        auto *icon = lv_label_create(btn);
        lv_label_set_text(icon, sym);
        lv_obj_set_style_text_color(icon, col(tint), 0);
        /* Plus/minus are Segoe MDL2 assets: only font_icons carries them, the
         * Montserrat face used to draw nothing at all here. */
        lv_obj_set_style_text_font(icon, &font_icons, 0);
        lv_obj_center(icon);
        return btn;
    };
    auto *minus = make_btn(-70, ICON_MINUS);
    auto *plus = make_btn(70, ICON_PLUS);
    if (minus_btn) {
        *minus_btn = minus;
    }
    if (plus_btn) {
        *plus_btn = plus;
    }
    (void)symbol;
    return slider;
}

void ScreenSettings::build_ui()
{
    root_ = lv_obj_create(nullptr);
    style_reset(root_);
    lv_obj_set_size(root_, SCR_W, SCR_H);
    lv_obj_set_style_bg_color(root_, col(C_BG), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);

    /* ---------------- main page ---------------- */
    page_main_ = create_page(root_);
    lv_obj_remove_flag(page_main_, LV_OBJ_FLAG_SCROLLABLE);

    auto *title = lv_label_create(page_main_);
    lv_label_set_text(title, "系统设置");
    lv_obj_set_style_text_color(title, col(C_TEXT), 0);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 34);

    auto *list = main_list_ = lv_obj_create(page_main_);
    style_reset(list);
    lv_obj_set_size(list, SCR_W, 258);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 64);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_style_pad_bottom(list, 48, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);
    lv_obj_add_event_cb(list, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL_END, nullptr);

    /* Flat direct children inside main_list_ (matching wifi_list.cpp for 60 FPS scrolling) */
    create_group_title(list, "连接");
    create_row(list, ICON_WIFI, "Wi-Fi", C_BLUE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            self->refresh_wifi_state();
            Display::get_instance().trigger_ui_action("OpenWifiList");
        }
    }, this, &label_wifi_value_);
    create_row(list, ICON_WIFI, "二维码配网", C_BLUE, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) WifiProvisioning::get_instance().show_qr_setup();
    }, this, nullptr);
    create_row(list, ICON_BT, "蓝牙", C_CYAN, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            self->refresh_bluetooth_state();
            self->show_page(Page::Bluetooth);
        }
    }, this, &label_bt_value_);
    create_row(list, ICON_WIFI, "局域网管理", C_BLUE, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        static_cast<ScreenSettings *>(lv_event_get_user_data(e))->show_lan_pairing();
    }, this, nullptr);
    create_group_title(list, "账号与服务");
    create_row(list, WI_CLOUD, "云端绑定", C_BLUE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            self->show_page(Page::Cloud);
        }
    }, this, &label_cloud_value_);
    create_row(list, WI_CHAT, "小智绑定", C_BLUE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        static_cast<ScreenSettings *>(lv_event_get_user_data(event))->show_page(Page::XiaoZhi);
    }, this, &label_xiaozhi_value_);
    create_row(list, WI_VIDEO, "远程监控", C_BLUE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        static_cast<ScreenSettings *>(lv_event_get_user_data(event))->show_page(Page::Monitor);
    }, this, nullptr, &font_ui_20);
    create_group_title(list, "外观与声音");
    create_row(list, WI_ALBUM, "主题风格", C_BLUE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        static_cast<ScreenSettings *>(lv_event_get_user_data(event))->show_page(Page::Theme);
    }, this, &label_theme_value_);
    create_row(list, ICON_SOUND, "声音", C_GREEN, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            self->show_page(Page::Sound);
        }
    }, this, &label_sound_value_);
    create_row(list, WI_MUSIC, "默认音乐播放器", C_GREEN, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        watch_config::update_and_save([](watch_config::Config &cfg) {
            using App = watch_config::MusicApp;
            cfg.default_music_app = cfg.default_music_app == App::Unset ? App::Music :
                                    cfg.default_music_app == App::Music ? App::Netease : App::Unset;
        });
        self->refresh_cloud_and_about();
    }, this, &label_music_app_value_);
    create_row(list, ICON_DISPLAY, "显示", C_ORANGE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            self->show_page(Page::Display);
        }
    }, this, &label_display_value_);
    create_row(list, WI_TIMER, "电量外环", C_GREEN, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        watch_config::update_and_save([](watch_config::Config &cfg) { cfg.cc_batt_ring = !cfg.cc_batt_ring; });
        self->refresh_cloud_and_about();
    }, this, &label_cc_ring_value_);

    create_group_title(list, "系统");
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    create_row(list, WI_PEN, "触摸校准", C_CYAN, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        extern void vocat_shell_request_calibration();
        vocat_shell_request_calibration();
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        set_label_if_changed(self->label_shell_calibration_, "请松手");
    }, this, &label_shell_calibration_);
#endif
    create_row(list, WI_REFRESH, "系统更新", C_GREEN, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            self->show_page(Page::Ota);
        }
    }, this, &label_ota_value_);
    create_row(list, ICON_INFO, "关于本机", C_PURPLE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            self->show_page(Page::About);
        }
    }, this, nullptr);
    create_row(list, ICON_POWER, "重启设备", C_ORANGE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) {
            self->show_page(Page::Main);
            esp_restart();
        }
    }, this, nullptr);

    /* ---------------- theme picker page ---------------- */
    page_theme_ = create_page(root_);
    lv_obj_remove_flag(page_theme_, LV_OBJ_FLAG_SCROLLABLE);
    create_sub_header(page_theme_, "主题风格");

    auto *theme_col = lv_obj_create(page_theme_);
    style_reset(theme_col);
    lv_obj_set_size(theme_col, 260, 260);
    lv_obj_align(theme_col, LV_ALIGN_TOP_MID, 0, 64);
    lv_obj_set_flex_flow(theme_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(theme_col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(theme_col, 10, 0);

    for (int i = 0; i < 3; ++i) {
        const auto &p = watch_ui::palette_for(i);
        lv_obj_t *tc = lv_obj_create(theme_col);
        style_reset(tc);
        lv_obj_set_size(tc, 248, 68);
        lv_obj_set_style_bg_color(tc, col(p.surface), 0);
        lv_obj_set_style_bg_opa(tc, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(tc, col(p.surface_press), LV_STATE_PRESSED);
        lv_obj_set_style_radius(tc, p.card_radius, 0);
        lv_obj_add_flag(tc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(tc, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
        lv_obj_add_event_cb(tc, [](lv_event_t *event) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
            auto *target = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
            if (!self || !target) return;
            const int idx = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(target)));
            watch_ui::set_theme(idx, true);
            self->refresh_theme_cards();
            self->refresh_value_labels();
        }, LV_EVENT_SHORT_CLICKED, this);

        /* Palette preview disc: primary accent fill + inner secondary dot */
        lv_obj_t *swatch = lv_obj_create(tc);
        style_reset(swatch);
        lv_obj_set_size(swatch, 36, 36);
        lv_obj_set_style_radius(swatch, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(swatch, col(p.accent), 0);
        lv_obj_set_style_bg_opa(swatch, LV_OPA_COVER, 0);
        lv_obj_set_pos(swatch, 10, 16);
        lv_obj_remove_flag(swatch, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *subdot = lv_obj_create(swatch);
        style_reset(subdot);
        lv_obj_set_size(subdot, 14, 14);
        lv_obj_set_style_radius(subdot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(subdot, col(p.accent_alt != p.accent ? p.accent_alt : p.bg), 0);
        lv_obj_set_style_bg_opa(subdot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(subdot, 2, 0);
        lv_obj_set_style_border_color(subdot, col(p.surface), 0);
        lv_obj_align(subdot, LV_ALIGN_BOTTOM_RIGHT, 1, 1);
        lv_obj_remove_flag(subdot, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *tname = lv_label_create(tc);
        lv_obj_set_style_text_font(tname, &font_ui_20, 0);
        lv_obj_set_style_text_color(tname, col(p.text), 0);
        lv_obj_set_width(tname, 150);
        lv_label_set_long_mode(tname, LV_LABEL_LONG_CLIP);
        lv_label_set_text(tname, p.name);
        lv_obj_set_pos(tname, 56, 10);

        lv_obj_t *tdesc = lv_label_create(tc);
        lv_obj_set_style_text_font(tdesc, &font_ui_14, 0);
        lv_obj_set_style_text_color(tdesc, col(p.text_sub), 0);
        lv_obj_set_width(tdesc, 154);
        lv_label_set_long_mode(tdesc, LV_LABEL_LONG_CLIP);
        lv_label_set_text(tdesc, p.desc);
        lv_obj_set_pos(tdesc, 56, 40);

        lv_obj_t *chk = lv_obj_create(tc);
        style_reset(chk);
        lv_obj_set_size(chk, 26, 26);
        lv_obj_set_style_radius(chk, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_pos(chk, 212, 21);
        lv_obj_remove_flag(chk, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *chk_ic = lv_label_create(chk);
        lv_obj_set_style_text_font(chk_ic, &font_icons, 0);
        lv_label_set_text(chk_ic, WI_CHECK);
        lv_obj_center(chk_ic);

        theme_cards_[i] = tc;
        theme_checks_[i] = chk;
    }

    /* ---------------- wifi page ---------------- */
    page_wifi_ = create_page(root_);
    create_sub_header(page_wifi_, "WLAN");
    label_wifi_detail_ = lv_label_create(page_wifi_);
    lv_label_set_long_mode(label_wifi_detail_, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label_wifi_detail_, COL_W);
    lv_obj_set_style_text_color(label_wifi_detail_, col(C_TEXT), 0);
    lv_obj_set_style_text_font(label_wifi_detail_, &font_ui_20, 0);
    lv_obj_set_style_text_align(label_wifi_detail_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label_wifi_detail_, "未连接");
    lv_obj_align(label_wifi_detail_, LV_ALIGN_TOP_MID, 0, 80);

    auto *wifi_hint = lv_label_create(page_wifi_);
    lv_label_set_text(wifi_hint, "手机连接热点后打开配网页\n即可更换网络");
    lv_obj_set_style_text_color(wifi_hint, col(C_DIM), 0);
    lv_obj_set_style_text_font(wifi_hint, &font_ui_14, 0);
    lv_obj_set_style_text_align(wifi_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(wifi_hint, LV_ALIGN_TOP_MID, 0, 130);

    auto *ap_btn = lv_obj_create(page_wifi_);
    style_reset(ap_btn);
    lv_obj_set_size(ap_btn, 200, 46);
    lv_obj_set_style_radius(ap_btn, 23, 0);
    lv_obj_set_style_bg_color(ap_btn, col(C_BLUE), 0);
    lv_obj_set_style_bg_opa(ap_btn, LV_OPA_80, 0);
    lv_obj_align(ap_btn, LV_ALIGN_TOP_MID, 0, 200);
    lv_obj_add_flag(ap_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ap_btn, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        BROOKESIA_CHECK_NULL_EXIT(self, "Context is null");
        auto result = WifiHelper::call_function_async(WifiHelper::FunctionId::TriggerSoftApProvisionStart);
        BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to start SoftAP provisioning");
        BROOKESIA_LOGI("SoftAP provisioning requested");
    }, LV_EVENT_CLICKED, this);
    auto *ap_label = lv_label_create(ap_btn);
    lv_label_set_text(ap_label, "重新配网");
    lv_obj_set_style_text_color(ap_label, col(C_TEXT), 0);
    lv_obj_set_style_text_font(ap_label, &font_ui_20, 0);
    lv_obj_center(ap_label);

    /* ---------------- bluetooth page ---------------- */
    page_bluetooth_ = create_page(root_);
    create_sub_header(page_bluetooth_, "蓝牙");
    auto *bt_card = create_card(page_bluetooth_);
    lv_obj_align(bt_card, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_pad_left(bt_card, 0, 0);

    auto *bt_row = create_row(bt_card, ICON_BT, "蓝牙", C_CYAN, nullptr, nullptr, nullptr);
    sw_bluetooth_ = lv_switch_create(bt_row);
    lv_obj_set_size(sw_bluetooth_, 46, 26);
    lv_obj_align(sw_bluetooth_, LV_ALIGN_RIGHT_MID, -14, 0);
    lv_obj_add_event_cb(sw_bluetooth_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self == nullptr) {
            return;
        }
        auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(event));
        const bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
        if (BtSpeakerHelper::is_available()) {
            auto ok = on ? BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Start)
                         : BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Stop);
            BROOKESIA_LOGI("BtSpeaker %1%: %2%", on ? "start" : "stop", ok);
            Display::get_instance().post_backend_task([on]() {
                watch_config::update_and_save([on](watch_config::Config &c) { c.bt_enabled = on; });
            });
            self->refresh_bluetooth_state();
            return;
        }
        if (!self->is_bluetooth_available_ || !BtHelper::is_running()) {
            return;
        }
        auto result = on ? BtHelper::call_function_async(BtHelper::FunctionId::Start)
                      : BtHelper::call_function_async(BtHelper::FunctionId::Stop);
        BROOKESIA_LOGI("Bluetooth %1%: %2%", on ? "started" : "stopped", result);
        Display::get_instance().post_backend_task([on]() {
            watch_config::update_and_save([on](watch_config::Config &c) { c.bt_enabled = on; });
        });
        self->refresh_bluetooth_state();
    }, LV_EVENT_VALUE_CHANGED, this);

    lv_obj_add_event_cb(bt_row, [](lv_event_t *e) {
        auto *sw = static_cast<lv_obj_t *>(lv_event_get_user_data(e));
        lv_obj_set_state(sw, LV_STATE_CHECKED, !lv_obj_has_state(sw, LV_STATE_CHECKED));
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
    }, LV_EVENT_SHORT_CLICKED, sw_bluetooth_);
    create_separator(bt_card);
    create_row(bt_card, WI_PEN, "蓝牙名称", C_PURPLE, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(e))) {
            self->open_bt_name_editor();
        }
    }, this, &label_bt_name_);
    lv_obj_set_width(label_bt_name_, 94);

    label_bt_detail_ = lv_label_create(page_bluetooth_);
    lv_obj_set_width(label_bt_detail_, COL_W);
    lv_label_set_long_mode(label_bt_detail_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(label_bt_detail_, col(C_DIM), 0);
    lv_obj_set_style_text_font(label_bt_detail_, &font_ui_14, 0);
    lv_obj_set_style_text_align(label_bt_detail_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label_bt_detail_, "");
    lv_obj_align(label_bt_detail_, LV_ALIGN_TOP_MID, 0, 232);

    /* ---------------- bluetooth rename page (shared alphabetical RoundKeyboard) ---------------- */
    page_bt_name_ = create_page(root_);
    lv_obj_remove_flag(page_bt_name_, LV_OBJ_FLAG_SCROLLABLE);
    {
        const auto &t = watch_ui::theme();
        bt_name_title_lbl_ = lv_label_create(page_bt_name_);
        lv_obj_set_style_text_font(bt_name_title_lbl_, &font_ui_14, 0);
        lv_obj_set_style_text_color(bt_name_title_lbl_, col(C_DIM), 0);
        lv_obj_set_width(bt_name_title_lbl_, 170);
        lv_label_set_long_mode(bt_name_title_lbl_, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(bt_name_title_lbl_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(bt_name_title_lbl_, LV_ALIGN_TOP_MID, 0, 18);
        lv_label_set_text(bt_name_title_lbl_, "修改蓝牙名称");

        lv_obj_t *back = lv_button_create(page_bt_name_);
        lv_obj_set_pos(back, 76, 44);
        lv_obj_set_size(back, 34, 30);
        lv_obj_set_style_radius(back, 15, 0);
        lv_obj_set_style_bg_color(back, col(t.surface), 0);
        lv_obj_set_style_bg_color(back, col(t.surface_press), LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(back, 0, 0);
        lv_obj_set_style_pad_all(back, 0, 0);
        lv_obj_remove_flag(back, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(back, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            if (auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(e))) {
                self->show_page(Page::Bluetooth);
            }
        }, LV_EVENT_CLICKED, this);
        lv_obj_t *back_lbl = lv_label_create(back);
        lv_label_set_text(back_lbl, ICON_CHEV_L);
        lv_obj_set_style_text_font(back_lbl, &font_icons, 0);
        lv_obj_set_style_text_color(back_lbl, col(C_TEXT), 0);
        lv_obj_center(back_lbl);

        lv_obj_t *hint_pill = lv_obj_create(page_bt_name_);
        style_reset(hint_pill);
        lv_obj_set_pos(hint_pill, 116, 44);
        lv_obj_set_size(hint_pill, 168, 30);
        lv_obj_set_style_radius(hint_pill, 15, 0);
        lv_obj_set_style_bg_color(hint_pill, col(t.surface), 0);
        lv_obj_set_style_bg_opa(hint_pill, LV_OPA_COVER, 0);
        lv_obj_t *hint_lbl = lv_label_create(hint_pill);
        lv_obj_set_style_text_font(hint_lbl, &font_ui_14, 0);
        lv_obj_set_style_text_color(hint_lbl, col(C_DIM), 0);
        lv_label_set_text(hint_lbl, "仅支持英文/数字/符号");
        lv_obj_center(hint_lbl);

        lv_obj_t *box = lv_obj_create(page_bt_name_);
        style_reset(box);
        lv_obj_set_pos(box, 56, 78);
        lv_obj_set_size(box, 248, 34);
        lv_obj_set_style_radius(box, 14, 0);
        lv_obj_set_style_bg_color(box, col(t.surface), 0);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(box, 2, 0);
        lv_obj_set_style_border_color(box, col(t.accent), 0);
        lv_obj_set_style_pad_hor(box, 12, 0);

        bt_name_field_lbl_ = lv_label_create(box);
        lv_obj_set_style_text_font(bt_name_field_lbl_, &font_ui_20, 0);
        lv_obj_set_style_text_color(bt_name_field_lbl_, col(C_TEXT), 0);
        lv_obj_set_width(bt_name_field_lbl_, 180);
        lv_label_set_long_mode(bt_name_field_lbl_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_align(bt_name_field_lbl_, LV_ALIGN_LEFT_MID, 0, 0);

        bt_name_count_lbl_ = lv_label_create(box);
        lv_obj_set_style_text_font(bt_name_count_lbl_, &font_ui_14, 0);
        lv_obj_set_style_text_color(bt_name_count_lbl_, col(C_DIM), 0);
        lv_obj_align(bt_name_count_lbl_, LV_ALIGN_RIGHT_MID, 0, 0);

        bt_name_kb_.create(page_bt_name_, 116, "保存", {
            .on_char = [this](char c) {
                if (bt_name_saving_) return;
                const unsigned char uc = static_cast<unsigned char>(c);
                if (uc >= 0x20 && uc <= 0x7E && bt_name_draft_.size() < 31) {
                    bt_name_draft_.push_back(c);
                    refresh_bt_name_input();
                }
            },
            .on_backspace = [this]() {
                if (bt_name_saving_ || bt_name_draft_.empty()) return;
                bt_name_draft_.pop_back();
                refresh_bt_name_input();
            },
            .on_confirm = [this]() { save_bt_name(); },
            .on_mode_changed = {},
        });
    }

    /* ---------------- sound page ---------------- */
    page_sound_ = create_page(root_);
    slider_sound_ = create_slider_page(page_sound_, "声音", C_GREEN, ICON_SOUND,
                                       &label_sound_sub_value_, &btn_sound_minus_, &btn_sound_plus_);
    lv_obj_add_event_cb(slider_sound_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        BROOKESIA_CHECK_NULL_EXIT(self, "Context is null");
        auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(event));
        if (!lv_obj_has_state(slider, LV_STATE_PRESSED)) {
            return;
        }
        self->current_volume_ = lv_slider_get_value(slider);
        self->refresh_value_labels();
        GeneralServices::get_instance().set_user_volume(self->current_volume_);
    }, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(btn_sound_minus_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        BROOKESIA_CHECK_NULL_EXIT(self, "Context is null");
        if (self->current_volume_ > VOLUME_MIN) {
            self->current_volume_--;
            GeneralServices::get_instance().set_user_volume(self->current_volume_);
            self->refresh_value_labels();
        }
    }, LV_EVENT_CLICKED, this);
    lv_obj_add_event_cb(btn_sound_plus_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        BROOKESIA_CHECK_NULL_EXIT(self, "Context is null");
        if (self->current_volume_ < VOLUME_MAX) {
            self->current_volume_++;
            GeneralServices::get_instance().set_user_volume(self->current_volume_);
            self->refresh_value_labels();
        }
    }, LV_EVENT_CLICKED, this);

    /* ---------------- display page ---------------- */
    page_display_ = create_page(root_);
    slider_display_ = create_slider_page(page_display_, "显示", C_ORANGE, ICON_DISPLAY,
                                         &label_display_sub_value_, &btn_display_minus_, &btn_display_plus_);
    lv_obj_add_event_cb(slider_display_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        BROOKESIA_CHECK_NULL_EXIT(self, "Context is null");
        auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(event));
        if (!lv_obj_has_state(slider, LV_STATE_PRESSED)) {
            return;
        }
        self->current_brightness_ = lv_slider_get_value(slider);
        self->refresh_value_labels();
        DisplayHelper::call_function_async(
            DisplayHelper::FunctionId::SetBacklightBrightness,
            Display::get_instance().display_output_id_, self->current_brightness_);
    }, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(btn_display_minus_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        BROOKESIA_CHECK_NULL_EXIT(self, "Context is null");
        if (self->current_brightness_ > BRIGHTNESS_MIN) {
            self->current_brightness_--;
            DisplayHelper::call_function_async(
                DisplayHelper::FunctionId::SetBacklightBrightness,
                Display::get_instance().display_output_id_, self->current_brightness_);
            self->refresh_value_labels();
        }
    }, LV_EVENT_CLICKED, this);
    lv_obj_add_event_cb(btn_display_plus_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        BROOKESIA_CHECK_NULL_EXIT(self, "Context is null");
        if (self->current_brightness_ < BRIGHTNESS_MAX) {
            self->current_brightness_++;
            DisplayHelper::call_function_async(
                DisplayHelper::FunctionId::SetBacklightBrightness,
                Display::get_instance().display_output_id_, self->current_brightness_);
            self->refresh_value_labels();
        }
    }, LV_EVENT_CLICKED, this);

    /* ---------------- cloud bind page (SOLID filled Hero ID card — zero hollow border!) ---------------- */
    page_monitor_ = create_page(root_);
    create_sub_header(page_monitor_, "远程监控");
    auto *monitor_permission = create_row(page_monitor_, WI_VIDEO, "允许远程监控", C_BLUE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        auto &client = watch_cloud::CloudClient::get_instance();
        if (!client.monitoring_allowed()) {
            self->show_monitor_confirmation();
            return;
        }
        client.set_monitoring_allowed(false);
        self->refresh_cloud_and_about();
    }, this, &label_monitor_permission_, &font_ui_20);
    lv_obj_align(monitor_permission, LV_ALIGN_TOP_MID, 0, 108);
    auto *monitor_page = create_row(page_monitor_, WI_ALBUM, "监控时全屏", C_BLUE, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        watch_config::update_and_save([](watch_config::Config &cfg) { cfg.monitor_auto_open = !cfg.monitor_auto_open; });
        self->refresh_cloud_and_about();
    }, this, &label_monitor_value_, &font_ui_20);
    lv_obj_align(monitor_page, LV_ALIGN_TOP_MID, 0, 179);

    page_cloud_ = create_page(root_);
    lv_obj_remove_flag(page_cloud_, LV_OBJ_FLAG_SCROLLABLE);
    create_sub_header(page_cloud_, "云端绑定");

    cloud_id_card_ = lv_obj_create(page_cloud_);
    lv_obj_remove_style_all(cloud_id_card_);
    watch_ui::apply_solid_accent_card(cloud_id_card_, false, 20);
    lv_obj_set_size(cloud_id_card_, 244, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(cloud_id_card_, 14, 0);
    lv_obj_set_style_pad_hor(cloud_id_card_, 14, 0);
    lv_obj_set_flex_flow(cloud_id_card_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cloud_id_card_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(cloud_id_card_, 10, 0);
    lv_obj_align(cloud_id_card_, LV_ALIGN_TOP_MID, 0, 100);
    lv_obj_remove_flag(cloud_id_card_, LV_OBJ_FLAG_SCROLLABLE);

    label_cloud_cid_cap_ = lv_label_create(cloud_id_card_);
    lv_obj_set_style_text_font(label_cloud_cid_cap_, &font_ui_14, 0);
    lv_obj_set_style_text_color(label_cloud_cid_cap_, col(watch_ui::theme().accent_fg), 0);
    lv_obj_set_style_text_opa(label_cloud_cid_cap_, LV_OPA_80, 0);
    lv_label_set_text(label_cloud_cid_cap_, "vocat.yqreal.top/console");

    label_cloud_cid_val_ = lv_label_create(cloud_id_card_);
    lv_obj_set_style_text_font(label_cloud_cid_val_, &font_ui_20, 0);
    lv_obj_set_style_text_color(label_cloud_cid_val_, col(watch_ui::theme().accent_fg), 0);
    const std::string perm_id = watch_config::permanent_device_id();
    lv_label_set_text(label_cloud_cid_val_, perm_id.c_str());

    label_cloud_status_ = lv_label_create(page_cloud_);
    lv_obj_set_width(label_cloud_status_, 228);
    lv_label_set_long_mode(label_cloud_status_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(label_cloud_status_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(label_cloud_status_, &font_ui_14, 0);
    lv_obj_set_style_text_color(label_cloud_status_, col(watch_ui::theme().text_sub), 0);
    lv_label_set_text(label_cloud_status_, "正在获取云端状态…");
    lv_obj_align(label_cloud_status_, LV_ALIGN_TOP_MID, 0, 193);

    btn_cloud_action_ = lv_obj_create(page_cloud_);
    style_reset(btn_cloud_action_);
    lv_obj_set_size(btn_cloud_action_, 188, 48);
    lv_obj_set_style_radius(btn_cloud_action_, 23, 0);
    lv_obj_set_style_bg_opa(btn_cloud_action_, LV_OPA_COVER, 0);
    lv_obj_align(btn_cloud_action_, LV_ALIGN_TOP_MID, 0, 255);
    lv_obj_add_flag(btn_cloud_action_, LV_OBJ_FLAG_CLICKABLE);
    label_cloud_btn_ = lv_label_create(btn_cloud_action_);
    lv_obj_set_style_text_font(label_cloud_btn_, &font_ui_20, 0);
    lv_label_set_text(label_cloud_btn_, "重新连接云端");
    lv_obj_center(label_cloud_btn_);
    lv_obj_add_event_cb(btn_cloud_action_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (!self) return;
        const auto cs = watch_cloud::CloudClient::get_instance().snapshot();
        if (cs.bound) {
            if (!cs.unbind_pending) self->show_unbind_confirmation(cs.binding_generation);
        } else {
            watch_cloud::CloudClient::get_instance().reconnect_now();
        }
        self->refresh_cloud_and_about();
    }, LV_EVENT_CLICKED, this);

    /* ---------------- phone-style system OTA update page ---------------- */
    page_ota_ = create_page(root_);
    lv_obj_set_flex_flow(page_ota_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(page_ota_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(page_ota_, 10, 0);
    lv_obj_set_style_pad_bottom(page_ota_, 52, 0);
    lv_obj_add_event_cb(page_ota_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    create_sub_header(page_ota_, "系统更新");

    page_xiaozhi_ = create_page(root_);
    create_sub_header(page_xiaozhi_, "小智绑定");
    auto binding_label = [&](const lv_font_t *font, int y, uint32_t color) {
        auto *label = lv_label_create(page_xiaozhi_);
        lv_obj_set_width(label, 230);
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(label, font, 0);
        lv_obj_set_style_text_color(label, col(color), 0);
        lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
        return label;
    };
    label_xiaozhi_code_ = binding_label(&font_ui_28, 137, watch_ui::theme().text);
    label_xiaozhi_hint_ = binding_label(&font_ui_14, 203, watch_ui::theme().text_sub);
    auto *xiaozhi_refresh = watch_ui::create_solid_pill(page_xiaozhi_, "刷新绑定状态",
        watch_ui::theme().surface_hi, watch_ui::theme().text, 166, 48);
    lv_obj_align(xiaozhi_refresh, LV_ALIGN_TOP_MID, 0, 258);
    lv_obj_add_event_cb(xiaozhi_refresh, [](lv_event_t *event) {
        watch_cloud::CloudClient::get_instance().refresh_xiaozhi_binding(true);
        static_cast<ScreenSettings *>(lv_event_get_user_data(event))->refresh_cloud_and_about();
    }, LV_EVENT_SHORT_CLICKED, this);

    /* 1. SOLID Accent Version Hero Card (ZERO hollow green border!) */
    ota_hero_card_ = lv_obj_create(page_ota_);
    lv_obj_remove_style_all(ota_hero_card_);
    watch_ui::apply_theme_card(ota_hero_card_, false, 20);
    lv_obj_set_size(ota_hero_card_, 238, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(ota_hero_card_, 12, 0);
    lv_obj_set_style_pad_hor(ota_hero_card_, 12, 0);
    lv_obj_set_flex_flow(ota_hero_card_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ota_hero_card_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(ota_hero_card_, 4, 0);
    lv_obj_remove_flag(ota_hero_card_, LV_OBJ_FLAG_SCROLLABLE);

    label_ota_badge_ = lv_label_create(ota_hero_card_);
    lv_obj_set_style_text_font(label_ota_badge_, &font_ui_14, 0);
    lv_obj_set_style_text_color(label_ota_badge_, col(watch_ui::theme().accent_fg), 0);
    lv_obj_set_style_text_opa(label_ota_badge_, LV_OPA_80, 0);
    lv_label_set_text(label_ota_badge_, "已安装");

    label_ota_ver_ = lv_label_create(ota_hero_card_);
    lv_obj_set_style_text_font(label_ota_ver_, &font_ui_20, 0);
    lv_obj_set_width(label_ota_ver_, 212);
    lv_label_set_long_mode(label_ota_ver_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label_ota_ver_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(label_ota_ver_, col(watch_ui::theme().accent_fg), 0);
    lv_label_set_text(label_ota_ver_, "正在检查更新…");

    label_ota_meta_ = lv_label_create(ota_hero_card_);
    lv_obj_set_width(label_ota_meta_, 210);
    lv_label_set_long_mode(label_ota_meta_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label_ota_meta_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(label_ota_meta_, &font_ui_14, 0);
    lv_obj_set_style_text_color(label_ota_meta_, col(watch_ui::theme().accent_fg), 0);
    lv_obj_set_style_text_opa(label_ota_meta_, LV_OPA_80, 0);
    lv_label_set_text(label_ota_meta_, "");

    /* 2. Changelog / release notes card */
    ota_notes_card_ = lv_obj_create(page_ota_);
    watch_ui::apply_theme_card(ota_notes_card_, false);
    lv_obj_set_size(ota_notes_card_, 244, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(ota_notes_card_, 10, 0);
    lv_obj_set_style_pad_hor(ota_notes_card_, 12, 0);
    lv_obj_set_flex_flow(ota_notes_card_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ota_notes_card_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_gap(ota_notes_card_, 5, 0);
    lv_obj_remove_flag(ota_notes_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ota_notes_card_, LV_OBJ_FLAG_HIDDEN);
    themed_rows_.push_back(ota_notes_card_);

    label_ota_notes_cap_ = lv_label_create(ota_notes_card_);
    lv_obj_set_style_text_font(label_ota_notes_cap_, &font_ui_14, 0);
    lv_obj_set_style_text_color(label_ota_notes_cap_, col(watch_ui::theme().accent), 0);
    lv_label_set_text(label_ota_notes_cap_, "更新内容");

    label_ota_notes_ = lv_label_create(ota_notes_card_);
    lv_obj_set_width(label_ota_notes_, 218);
    lv_label_set_long_mode(label_ota_notes_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(label_ota_notes_, &font_ui_14, 0);
    lv_obj_set_style_text_color(label_ota_notes_, col(watch_ui::theme().text_sub), 0);
    lv_label_set_text(label_ota_notes_, "");

    /* 3. Progress & action card */
    about_ota_card_ = lv_obj_create(page_ota_);
    watch_ui::apply_theme_card(about_ota_card_, false);
    lv_obj_set_size(about_ota_card_, 244, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(about_ota_card_, 12, 0);
    lv_obj_set_style_pad_hor(about_ota_card_, 12, 0);
    lv_obj_set_flex_flow(about_ota_card_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(about_ota_card_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(about_ota_card_, 8, 0);
    lv_obj_remove_flag(about_ota_card_, LV_OBJ_FLAG_SCROLLABLE);
    themed_rows_.push_back(about_ota_card_);

    label_about_ota_ = lv_label_create(about_ota_card_);
    lv_obj_set_width(label_about_ota_, 218);
    lv_label_set_long_mode(label_about_ota_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label_about_ota_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(label_about_ota_, &font_ui_14, 0);
    lv_obj_set_style_text_color(label_about_ota_, col(watch_ui::theme().text_sub), 0);
    lv_label_set_text(label_about_ota_, "点击下方按钮检测新版本");

    bar_about_ota_ = lv_bar_create(about_ota_card_);
    lv_obj_set_size(bar_about_ota_, 202, 10);
    lv_obj_set_style_radius(bar_about_ota_, 5, LV_PART_MAIN);
    lv_obj_set_style_radius(bar_about_ota_, 5, LV_PART_INDICATOR);
    lv_bar_set_range(bar_about_ota_, 0, 100);
    lv_bar_set_value(bar_about_ota_, 0, LV_ANIM_OFF);
    lv_obj_add_flag(bar_about_ota_, LV_OBJ_FLAG_HIDDEN);

    label_ota_bg_hint_ = lv_label_create(about_ota_card_);
    lv_obj_set_width(label_ota_bg_hint_, 216);
    lv_label_set_long_mode(label_ota_bg_hint_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label_ota_bg_hint_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(label_ota_bg_hint_, &font_ui_14, 0);
    lv_obj_set_style_text_color(label_ota_bg_hint_, col(watch_ui::theme().text_sub), 0);
    lv_label_set_text(label_ota_bg_hint_, "退出页面仍会在后台继续下载");
    lv_obj_add_flag(label_ota_bg_hint_, LV_OBJ_FLAG_HIDDEN);

    btn_about_ota_ = lv_obj_create(about_ota_card_);
    style_reset(btn_about_ota_);
    lv_obj_set_size(btn_about_ota_, 196, 48);
    lv_obj_set_style_radius(btn_about_ota_, 24, 0);
    lv_obj_set_style_bg_opa(btn_about_ota_, LV_OPA_COVER, 0);
    lv_obj_add_flag(btn_about_ota_, LV_OBJ_FLAG_CLICKABLE);
    label_about_ota_btn_ = lv_label_create(btn_about_ota_);
    lv_obj_set_style_text_font(label_about_ota_btn_, &font_ui_20, 0);
    lv_label_set_text(label_about_ota_btn_, "检查更新");
    lv_obj_center(label_about_ota_btn_);
    lv_obj_add_event_cb(btn_about_ota_, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (!self) return;
        const auto cs = watch_cloud::CloudClient::get_instance().snapshot();
        if (cs.ota_stage == watch_cloud::OtaStage::Installing) return;
        if (!cs.ota_requested_version.empty()) {
            watch_cloud::CloudClient::get_instance().show_requested_ota();
            return;
        }
        if (cs.ota_ready_to_install || cs.ota_stage == watch_cloud::OtaStage::ReadyReboot) {
            watch_cloud::CloudClient::get_instance().confirm_and_install_ota();
            self->refresh_cloud_and_about();
            return;
        }
        if (cs.ota_stage == watch_cloud::OtaStage::Available && cs.ota_has_update) {
            if (!storage::sd_ready() && !storage::mount()) {
                self->refresh_cloud_and_about();
                return;
            }
            watch_cloud::CloudClient::get_instance().check_ota_async(true);
        } else if (cs.ota_stage != watch_cloud::OtaStage::Downloading &&
                   cs.ota_stage != watch_cloud::OtaStage::Verifying &&
                   cs.ota_stage != watch_cloud::OtaStage::Checking) {
            watch_cloud::CloudClient::get_instance().check_ota_async();
        }
        self->refresh_cloud_and_about();
    }, LV_EVENT_CLICKED, this);

    /* ---------------- about device page ---------------- */
    page_about_ = create_page(root_);
    lv_obj_set_flex_flow(page_about_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(page_about_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(page_about_, 12, 0);
    lv_obj_set_style_pad_bottom(page_about_, 48, 0);
    lv_obj_add_event_cb(page_about_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    create_sub_header(page_about_, "关于本机");

    auto *info_box = lv_obj_create(page_about_);
    watch_ui::apply_theme_card(info_box, false);
    /* Strictly inside R_safe=172 chord at y=66 (W_safe=257.6px) */
    lv_obj_set_size(info_box, 244, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_ver(info_box, 12, 0);
    lv_obj_set_style_pad_hor(info_box, 12, 0);
    lv_obj_remove_flag(info_box, LV_OBJ_FLAG_SCROLLABLE);
    themed_rows_.push_back(info_box);

    label_about_detail_ = lv_label_create(info_box);
    lv_obj_set_width(label_about_detail_, 218);
    lv_label_set_long_mode(label_about_detail_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(label_about_detail_, col(watch_ui::theme().text), 0);
    lv_obj_set_style_text_font(label_about_detail_, &font_ui_14, 0);
    lv_obj_set_style_text_align(label_about_detail_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label_about_detail_, "");
    lv_obj_center(label_about_detail_);

    btn_about_goto_ota_ = lv_obj_create(page_about_);
    style_reset(btn_about_goto_ota_);
    lv_obj_set_size(btn_about_goto_ota_, 196, 48);
    lv_obj_set_style_radius(btn_about_goto_ota_, 24, 0);
    lv_obj_set_style_bg_opa(btn_about_goto_ota_, LV_OPA_COVER, 0);
    lv_obj_add_flag(btn_about_goto_ota_, LV_OBJ_FLAG_CLICKABLE);
    label_about_goto_ota_ = lv_label_create(btn_about_goto_ota_);
    lv_obj_set_style_text_font(label_about_goto_ota_, &font_ui_20, 0);
    lv_label_set_text(label_about_goto_ota_, "前往系统更新");
    lv_obj_center(label_about_goto_ota_);
    lv_obj_add_event_cb(btn_about_goto_ota_, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenSettings *>(lv_event_get_user_data(event));
        if (self) self->show_page(Page::Ota);
    }, LV_EVENT_CLICKED, this);

    orbital_ring_.attach(root_, 344, 3);
    if (orbital_ring_.arc) lv_obj_add_flag(orbital_ring_.arc, LV_OBJ_FLAG_HIDDEN);

    show_page(Page::Main);
    apply_theme_styles();
}

void ScreenSettings::apply_theme_styles()
{
    if (!root_) return;
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(root_);
    orbital_ring_.restyle();
    for (auto *pg : themed_pages_) {
        if (pg) watch_ui::apply_screen_bg(pg);
    }
    for (auto *row : themed_rows_) {
        if (row) {
            lv_obj_set_style_bg_color(row, col(t.surface), 0);
            lv_obj_set_style_bg_color(row, col(t.surface_press), LV_STATE_PRESSED);
            lv_obj_set_style_border_width(row, 0, 0);
        }
    }
    for (auto *lbl : themed_row_titles_) {
        if (lbl) lv_obj_set_style_text_color(lbl, col(t.text), 0);
    }
    bt_name_kb_.restyle();
    if (slider_sound_) {
        lv_obj_set_style_bg_color(slider_sound_, col(t.track), LV_PART_MAIN);
        lv_obj_set_style_bg_color(slider_sound_, col(t.accent), LV_PART_INDICATOR);
    }
    if (slider_display_) {
        lv_obj_set_style_bg_color(slider_display_, col(t.track), LV_PART_MAIN);
        lv_obj_set_style_bg_color(slider_display_, col(t.warn), LV_PART_INDICATOR);
    }
    if (cloud_id_card_) {
        watch_ui::apply_solid_accent_card(cloud_id_card_, false, 20);
    }
    if (label_cloud_cid_cap_) lv_obj_set_style_text_color(label_cloud_cid_cap_, col(t.accent_fg), 0);
    if (label_cloud_cid_val_) lv_obj_set_style_text_color(label_cloud_cid_val_, col(t.accent_fg), 0);
    if (label_cloud_status_) lv_obj_set_style_text_color(label_cloud_status_, col(t.text_sub), 0);
    if (label_about_detail_) lv_obj_set_style_text_color(label_about_detail_, col(t.text), 0);
    if (ota_hero_card_) watch_ui::apply_theme_card(ota_hero_card_, false, 20);
    if (label_ota_badge_) lv_obj_set_style_text_color(label_ota_badge_, col(t.text_sub), 0);
    if (label_ota_ver_) lv_obj_set_style_text_color(label_ota_ver_, col(t.text), 0);
    if (label_ota_meta_) lv_obj_set_style_text_color(label_ota_meta_, col(t.text_sub), 0);
    if (label_xiaozhi_code_) lv_obj_set_style_text_color(label_xiaozhi_code_, col(t.text), 0);
    if (label_xiaozhi_hint_) lv_obj_set_style_text_color(label_xiaozhi_hint_, col(t.text_sub), 0);
    if (label_ota_notes_cap_) lv_obj_set_style_text_color(label_ota_notes_cap_, col(t.accent), 0);
    if (label_ota_notes_) lv_obj_set_style_text_color(label_ota_notes_, col(t.text_sub), 0);
    if (label_ota_bg_hint_) lv_obj_set_style_text_color(label_ota_bg_hint_, col(t.text_sub), 0);
    if (label_about_ota_) lv_obj_set_style_text_color(label_about_ota_, col(t.text_sub), 0);
    if (btn_about_goto_ota_) lv_obj_set_style_bg_color(btn_about_goto_ota_, col(t.accent), 0);
    if (label_about_goto_ota_) lv_obj_set_style_text_color(label_about_goto_ota_, col(t.accent_fg), 0);
    if (bar_about_ota_) {
        lv_obj_set_style_bg_color(bar_about_ota_, col(t.track), LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar_about_ota_, col(t.accent), LV_PART_INDICATOR);
    }
    refresh_theme_cards();
    refresh_value_labels();
    refresh_cloud_and_about();
}

void ScreenSettings::refresh_theme_cards()
{
    const int cur = static_cast<int>(watch_ui::current_theme_id());
    for (int i = 0; i < 3; ++i) {
        const auto &p = watch_ui::palette_for(i);
        const bool sel = (i == cur);
        if (theme_cards_[i]) {
            lv_obj_set_style_bg_color(theme_cards_[i], col(sel ? p.surface_hi : p.surface), 0);
            lv_obj_set_style_border_width(theme_cards_[i], 0, 0);
        }
        if (theme_checks_[i]) {
            lv_obj_set_style_bg_color(theme_checks_[i], col(sel ? p.accent : p.track), 0);
            lv_obj_set_style_bg_opa(theme_checks_[i], LV_OPA_COVER, 0);
            lv_obj_t *ic = lv_obj_get_child(theme_checks_[i], 0);
            if (ic) {
                if (sel) {
                    lv_obj_set_style_text_color(ic, col(p.accent_fg), 0);
                    lv_obj_remove_flag(ic, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(ic, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }
    }
}

void ScreenSettings::destroy_ui()
{
    close_lan_pairing();
    close_unbind_confirmation();
    close_monitor_confirmation();
    bt_name_kb_.destroy();
    orbital_ring_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    page_main_ = page_theme_ = page_cloud_ = page_wifi_ = page_bluetooth_ = page_bt_name_ = page_sound_ = page_display_ = page_ota_ = page_about_ = nullptr;
    main_list_ = bt_name_title_lbl_ = bt_name_field_lbl_ = bt_name_count_lbl_ = nullptr;
    label_monitor_value_ = nullptr;
    label_monitor_permission_ = nullptr;
    page_monitor_ = nullptr;
    label_theme_value_ = label_cloud_value_ = label_wifi_value_ = label_bt_value_ = label_sound_value_ = label_display_value_ = label_cc_ring_value_ = label_ota_value_ = nullptr;
    cloud_id_card_ = label_cloud_cid_cap_ = label_cloud_cid_val_ = label_cloud_status_ = btn_cloud_action_ = label_cloud_btn_ = nullptr;
    ota_hero_card_ = label_ota_badge_ = label_ota_ver_ = label_ota_meta_ = nullptr;
    ota_notes_card_ = label_ota_notes_cap_ = label_ota_notes_ = nullptr;
    about_ota_card_ = label_about_ota_ = bar_about_ota_ = label_ota_bg_hint_ = btn_about_ota_ = label_about_ota_btn_ = nullptr;
    btn_about_goto_ota_ = label_about_goto_ota_ = nullptr;
    for (int i = 0; i < 3; ++i) {
        theme_cards_[i] = nullptr;
        theme_checks_[i] = nullptr;
    }
    themed_pages_.clear();
    themed_rows_.clear();
    themed_row_titles_.clear();
    label_sound_sub_value_ = label_display_sub_value_ = nullptr;
    label_wifi_detail_ = label_bt_detail_ = label_bt_name_ = label_about_detail_ = nullptr;
    btn_sound_minus_ = btn_sound_plus_ = btn_display_minus_ = btn_display_plus_ = nullptr;
    sw_bluetooth_ = slider_sound_ = slider_display_ = nullptr;
}

void ScreenSettings::show_page(Page page, bool animate)
{
    if (page != Page::Main) close_lan_pairing();
    if (page != Page::Cloud) close_unbind_confirmation();
    if (page != Page::Monitor) close_monitor_confirmation();
    const Page prev_page = current_page_;
    current_page_ = page;

    struct {
        Page page;
        lv_obj_t **object;
    } entries[] = {
        {Page::Main, &page_main_},
        {Page::Theme, &page_theme_},
        {Page::Cloud, &page_cloud_},
        {Page::Monitor, &page_monitor_},
        {Page::XiaoZhi, &page_xiaozhi_},
        {Page::Wifi, &page_wifi_},
        {Page::Bluetooth, &page_bluetooth_},
        {Page::BtName, &page_bt_name_},
        {Page::Sound, &page_sound_},
        {Page::Display, &page_display_},
        {Page::Ota, &page_ota_},
        {Page::About, &page_about_},
    };
    for (auto &entry : entries) {
        if (*entry.object == nullptr) {
            continue;
        }
        if (entry.page == page) {
            lv_obj_remove_flag(*entry.object, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(*entry.object);
            lv_anim_delete(*entry.object, nullptr);
            if (animate && prev_page != page) {
                const bool going_back = (page == Page::Main) || (prev_page == Page::BtName && page == Page::Bluetooth);
                watch_ui::slide_in_panel_x(*entry.object, going_back ? -20 : 20, 115);
            } else {
                lv_obj_set_x(*entry.object, 0);
            }
        } else {
            lv_anim_delete(*entry.object, nullptr);
            lv_obj_set_x(*entry.object, 0);
            lv_obj_add_flag(*entry.object, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (orbital_ring_.arc) {
        lv_obj_add_flag(orbital_ring_.arc, LV_OBJ_FLAG_HIDDEN);
        if (page == Page::Ota) lv_obj_move_foreground(orbital_ring_.arc);
    }

    if (page == Page::Main) {
        refresh_value_labels();
        refresh_cloud_and_about();
    } else if (page == Page::Theme) {
        refresh_theme_cards();
    } else if (page == Page::Sound || page == Page::Display) {
        refresh_value_labels();
    } else if (page == Page::Cloud || page == Page::Monitor || page == Page::XiaoZhi || page == Page::Ota || page == Page::About) {
        if (page == Page::XiaoZhi) {
            watch_cloud::CloudClient::get_instance().refresh_xiaozhi_binding(true);
        }
        if (page == Page::Ota) {
            const auto cs = watch_cloud::CloudClient::get_instance().snapshot();
            if (cs.ota_stage == watch_cloud::OtaStage::Idle) {
                watch_cloud::CloudClient::get_instance().check_ota_async();
            }
        }
        refresh_cloud_and_about();
    } else if (page == Page::Wifi) {
        refresh_wifi_state();
    } else if (page == Page::Bluetooth) {
        refresh_value_labels();
        refresh_bluetooth_state();
    } else if (page == Page::BtName) {
        refresh_bt_name_input();
    }
}

void ScreenSettings::open_bt_name_editor()
{
    bt_name_saving_ = false;
    bt_name_draft_ = bt_name_.empty() ? watch_config::get().bt_name : bt_name_;
    bt_name_kb_.set_mode(watch_ui::RoundKeyboard::Mode::Lower, true);
    if (bt_name_title_lbl_) {
        set_label_if_changed(bt_name_title_lbl_, "修改蓝牙名称");
        lv_obj_set_style_text_color(bt_name_title_lbl_, col(C_DIM), 0);
    }
    show_page(Page::BtName);
}

void ScreenSettings::refresh_bt_name_input()
{
    if (bt_name_field_lbl_) {
        if (bt_name_draft_.empty()) {
            set_label_if_changed(bt_name_field_lbl_, "输入名称");
            lv_obj_set_style_text_color(bt_name_field_lbl_, col(C_DIM), 0);
        } else {
            set_label_if_changed(bt_name_field_lbl_, bt_name_draft_.c_str());
            lv_obj_set_style_text_color(bt_name_field_lbl_, col(C_TEXT), 0);
        }
    }
    if (bt_name_count_lbl_) {
        char cbuf[16];
        std::snprintf(cbuf, sizeof(cbuf), "%u/31", static_cast<unsigned>(bt_name_draft_.size()));
        set_label_if_changed(bt_name_count_lbl_, cbuf);
    }
}

void ScreenSettings::save_bt_name()
{
    if (bt_name_saving_) return;
    std::string trimmed;
    for (unsigned char ch : bt_name_draft_) {
        if (ch >= 0x20 && ch <= 0x7E) trimmed.push_back(static_cast<char>(ch));
    }
    while (!trimmed.empty() && trimmed.front() == ' ') trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
    if (trimmed.empty()) {
        if (bt_name_title_lbl_) {
            set_label_if_changed(bt_name_title_lbl_, "名称不能为空");
            lv_obj_set_style_text_color(bt_name_title_lbl_, col(watch_ui::theme().warn), 0);
        }
        return;
    }
    if (trimmed.size() > 31) trimmed.resize(31);
    bt_name_saving_ = true;
    if (bt_name_title_lbl_) {
        set_label_if_changed(bt_name_title_lbl_, "正在保存...");
        lv_obj_set_style_text_color(bt_name_title_lbl_, col(watch_ui::theme().accent), 0);
    }

    Display::get_instance().post_backend_task([this, new_name = std::move(trimmed)]() {
        watch_config::update_and_save([&new_name](watch_config::Config &c) { c.bt_name = new_name; });
        const auto saved_cfg = watch_config::get();

        if (BtSpeakerHelper::is_available()) {
            bool was_running = false;
            if (auto st_res = BtSpeakerHelper::call_function_sync<boost::json::object>(BtSpeakerHelper::FunctionId::GetState)) {
                BtSpeakerHelper::State st{};
                if (BROOKESIA_DESCRIBE_FROM_JSON(st_res.value(), st)) {
                    was_running = st.is_started ||
                                  st.general_state == BtSpeakerHelper::GeneralState::Started ||
                                  st.general_state == BtSpeakerHelper::GeneralState::Starting;
                }
            }
            if (was_running) {
                (void)BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Stop);
            }
            BtSpeakerHelper::Config bcfg{
                .device = {
                    .device_name = saved_cfg.bt_name,
                    .discoverable = true,
                    .connectable = true,
                },
                .stop_local_playback_on_connect = true,
            };
            auto cfg_json = BROOKESIA_DESCRIBE_TO_JSON(bcfg);
            if (cfg_json.is_object()) {
                (void)BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::SetConfig, cfg_json.as_object());
            }
            if (was_running || saved_cfg.bt_enabled) {
                (void)BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Start);
            }
        }

        Display::get_instance().send_display_task([this, final_name = saved_cfg.bt_name]() {
            bt_name_saving_ = false;
            bt_name_ = final_name;
            refresh_value_labels();
            if (current_page_ == Page::BtName) {
                show_page(Page::Bluetooth);
            }
        });
    });
}

void ScreenSettings::refresh_cloud_and_about()
{
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    if (label_shell_calibration_) {
        extern bool vocat_shell_calibrating();
        set_label_if_changed(label_shell_calibration_, vocat_shell_calibrating() ? "请松手" : "就绪");
    }
#endif
    const auto cs = watch_cloud::CloudClient::get_instance().snapshot();
    const auto &t = watch_ui::theme();

    const bool activated = cs.xiaozhi_state == "activated";
    const bool pending = cs.xiaozhi_state.starts_with("pending");
    if (label_xiaozhi_value_) {
        set_label_if_changed(label_xiaozhi_value_, activated ? "已绑定" : pending ? "待绑定" : "待查询");
    }
    if (current_page_ == Page::XiaoZhi && label_xiaozhi_code_) {
        if (pending) {
            watch_cloud::CloudClient::get_instance().refresh_xiaozhi_binding();
        }
        const std::string code = cs.xiaozhi_code.empty() ?
            (cs.xiaozhi_checking ? "正在查询小智" :
             activated ? "小智已绑定" : pending ? "等待绑定码" : "待确认绑定状态") :
            cs.xiaozhi_code.substr(0, 3) + " " + cs.xiaozhi_code.substr(3);
        lv_label_set_text(label_xiaozhi_code_, code.c_str());
        lv_label_set_text(label_xiaozhi_hint_, cs.xiaozhi_checking && cs.xiaozhi_code.empty() ? "正在获取最新绑定状态" :
            cs.xiaozhi_state.ends_with("offline") ? "请连接 Wi-Fi 后再试" :
            activated ? "请在小智官网解绑\n解绑后刷新此页" :
            !pending ? "请确认网络后重试" :
            "xiaozhi.me/console/agents\n在智能体内添加设备");
    }

    if (label_monitor_value_) set_label_if_changed(label_monitor_value_, watch_config::get().monitor_auto_open ? "开启" : "关闭");
    if (label_monitor_permission_) set_label_if_changed(label_monitor_permission_,
        watch_cloud::CloudClient::get_instance().monitoring_allowed() ? "已允许" : "已关闭");
    if (label_music_app_value_) set_label_if_changed(label_music_app_value_, watch_config::music_app_label(watch_config::get().default_music_app));
    if (label_cc_ring_value_) set_label_if_changed(label_cc_ring_value_, watch_config::get().cc_batt_ring ? "开启" : "关闭");
    if (label_cloud_value_) {
        if (cs.bound) {
            set_label_if_changed(label_cloud_value_, cs.unbind_pending ? "解绑中" : "已绑定");
        } else if (!cs.reclaim_code.empty()) {
            set_label_if_changed(label_cloud_value_, "待认领");
        } else if (cs.connected) {
            set_label_if_changed(label_cloud_value_, "未绑定");
        } else if (cs.last_error.find("密钥") != std::string::npos) {
            set_label_if_changed(label_cloud_value_, "密钥异常");
        } else {
            set_label_if_changed(label_cloud_value_, "离线");
        }
    }

    if (current_page_ == Page::Cloud && label_cloud_status_ && btn_cloud_action_ && label_cloud_btn_) {
        std::string st;
        bool warn_status = false;
        const bool reclaiming = !cs.reclaim_code.empty();
        lv_obj_set_style_text_font(label_cloud_status_, reclaiming ? &font_ui_20 : &font_ui_14, 0);
        if (reclaiming) {
            st = "设备确认码  " + cs.reclaim_code;
            lv_obj_set_style_bg_color(btn_cloud_action_, col(t.accent), 0);
            lv_obj_set_style_text_color(label_cloud_btn_, col(t.accent_fg), 0);
            set_label_if_changed(label_cloud_btn_, "刷新确认码");
        } else if (cs.bound) {
            st = cs.unbind_pending ? "解绑已提交\n联网后将自动确认" :
                (cs.connected ? "云端在线 · 已绑定账号\n" : "云端离线 · 已绑定账号\n") +
                 (cs.owner.empty() ? std::string("当前用户") : cs.owner);
            lv_obj_set_style_bg_color(btn_cloud_action_, col(t.danger), 0);
            lv_obj_set_style_text_color(label_cloud_btn_, col(0xFFFFFF), 0);
            lv_label_set_text(label_cloud_btn_, cs.unbind_pending ? "等待云端确认" : "解除云端绑定");
        } else {
            warn_status = !cs.connected && !cs.last_error.empty();
            st = cs.connected ? "云端在线 · 等待绑定\n在网页输入上方设备号即可"
                              : (cs.last_error.empty() ? "未连接云端 · 请确认 Wi-Fi" : cs.last_error);
            lv_obj_set_style_bg_color(btn_cloud_action_, col(t.accent), 0);
            lv_obj_set_style_text_color(label_cloud_btn_, col(t.accent_fg), 0);
            lv_label_set_text(label_cloud_btn_, "重新连接云端");
        }
        if (cs.unbind_pending) lv_obj_add_state(btn_cloud_action_, LV_STATE_DISABLED);
        else lv_obj_remove_state(btn_cloud_action_, LV_STATE_DISABLED);
        lv_obj_set_style_text_color(label_cloud_status_, warn_status ? col(0xFBBF24) : col(t.text_sub), 0);
        set_label_if_changed(label_cloud_status_, st.c_str());
    }

    const std::string fw = watch_config::firmware_version();

    if (label_ota_value_) {
        if (cs.ota_ready_to_install || cs.ota_stage == watch_cloud::OtaStage::ReadyReboot) {
            set_label_if_changed(label_ota_value_, "待重启");
        } else if (cs.ota_stage == watch_cloud::OtaStage::Downloading || cs.ota_stage == watch_cloud::OtaStage::Verifying) {
            char pbuf[16];
            snprintf(pbuf, sizeof(pbuf), "%d%%", cs.ota_progress);
            set_label_if_changed(label_ota_value_, pbuf);
        } else if (cs.ota_has_update && cs.ota_stage == watch_cloud::OtaStage::Available) {
            set_label_if_changed(label_ota_value_, "有新版");
        } else {
            std::string vtag = "v" + fw;
            set_label_if_changed(label_ota_value_, vtag.c_str());
        }
    }

    if (current_page_ == Page::Ota && label_ota_ver_ && label_ota_meta_ &&
        label_about_ota_ && bar_about_ota_ && btn_about_ota_ && label_about_ota_btn_) {
        const bool sd_ok = storage::sd_ready();
        const bool is_downloading = (cs.ota_stage == watch_cloud::OtaStage::Downloading ||
                                     cs.ota_stage == watch_cloud::OtaStage::Verifying);
        const bool is_ready = cs.ota_ready_to_install || (cs.ota_stage == watch_cloud::OtaStage::ReadyReboot);
        const bool failed = cs.ota_stage == watch_cloud::OtaStage::Error;
        const bool show_target = !cs.ota_transfer_version.empty() && (is_downloading || is_ready || failed);

        const std::string installed = "v" + fw;
        set_label_if_changed(label_ota_ver_, show_target ? ("v" + cs.ota_transfer_version).c_str() : installed.c_str());
        set_label_if_changed(label_ota_meta_, show_target ? ("当前 " + installed).c_str() :
                             cs.ota_channel == "beta" ? "更新渠道  测试版" : "更新渠道  稳定版");

        if (ota_notes_card_ && label_ota_notes_) {
            if (cs.ota_has_update && !cs.changelog.empty()) {
                lv_obj_remove_flag(ota_notes_card_, LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(label_ota_notes_, cs.changelog.c_str());
            } else {
                lv_obj_add_flag(ota_notes_card_, LV_OBJ_FLAG_HIDDEN);
            }
        }

        if (orbital_ring_.arc) {
            if (is_downloading || is_ready) lv_obj_remove_flag(orbital_ring_.arc, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(orbital_ring_.arc, LV_OBJ_FLAG_HIDDEN);
        }

        if (is_downloading || is_ready) {
            lv_obj_remove_flag(bar_about_ota_, LV_OBJ_FLAG_HIDDEN);
            lv_bar_set_value(bar_about_ota_, is_ready ? 100 : cs.ota_progress, LV_ANIM_OFF);
            orbital_ring_.set_progress(is_ready ? 100 : cs.ota_progress, is_ready ? t.success : t.accent);
        } else {
            lv_obj_add_flag(bar_about_ota_, LV_OBJ_FLAG_HIDDEN);
        }

        if (label_ota_bg_hint_) {
            if (is_downloading) {
                lv_obj_remove_flag(label_ota_bg_hint_, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(label_ota_bg_hint_, LV_OBJ_FLAG_HIDDEN);
            }
        }

        if (cs.ota_stage == watch_cloud::OtaStage::Installing) {
            lv_label_set_text(label_about_ota_, "即将熄屏安装，请保持供电");
            lv_label_set_text(label_about_ota_btn_, "正在重启");
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.surface_hi), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(t.text_sub), 0);
        } else if (!cs.ota_requested_version.empty() && !is_downloading) {
            lv_obj_set_style_text_color(label_about_ota_, col(failed ? t.warn : t.text_sub), 0);
            lv_label_set_text(label_about_ota_, failed ? cs.ota_status.c_str() :
                              ("云端请求下载 v" + cs.ota_requested_version).c_str());
            lv_label_set_text(label_about_ota_btn_, failed ? "重试下载" : "查看请求");
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.accent), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(t.accent_fg), 0);
        } else if (cs.ota_stage == watch_cloud::OtaStage::Installed) {
            lv_label_set_text(label_about_ota_, "新版本已启动，升级成功");
            lv_label_set_text(label_about_ota_btn_, "检查更新");
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.accent), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(t.accent_fg), 0);
        } else if (!sd_ok && cs.ota_stage == watch_cloud::OtaStage::Available && !is_ready) {
            lv_obj_set_style_text_color(label_about_ota_, col(t.warn), 0);
            lv_label_set_text(label_about_ota_,
                              ("发现新版本 v" + cs.latest_version + "\n请插入 SD 卡或使用网页刷机").c_str());
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.surface_hi), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(t.text_sub), 0);
            lv_label_set_text(label_about_ota_btn_, "检测 SD 卡");
        } else if (is_ready && !is_downloading) {
            lv_obj_set_style_text_color(label_about_ota_, col(t.success), 0);
            lv_label_set_text(label_about_ota_, "新固件已下载校验通过\n点击立即重启安装 (保留配置)");
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.success), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(0x041A0C), 0);
            lv_label_set_text(label_about_ota_btn_, "立即重启安装");
        } else if (is_downloading) {
            lv_obj_set_style_text_color(label_about_ota_, col(t.accent), 0);
            lv_label_set_text(label_about_ota_, cs.ota_status.empty() ? "正在后台下载…" : cs.ota_status.c_str());
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.surface_hi), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(t.text_sub), 0);
            char ptxt[24];
            snprintf(ptxt, sizeof(ptxt), "下载中 %d%%", cs.ota_progress);
            lv_label_set_text(label_about_ota_btn_,
                cs.ota_stage == watch_cloud::OtaStage::Verifying ? "正在校验" : ptxt);
        } else if (cs.ota_stage == watch_cloud::OtaStage::Checking) {
            lv_obj_set_style_text_color(label_about_ota_, col(t.text_sub), 0);
            lv_label_set_text(label_about_ota_, "正在连接云端检测新版本…");
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.surface_hi), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(t.text_sub), 0);
            lv_label_set_text(label_about_ota_btn_, "检测中…");
        } else if (cs.ota_stage == watch_cloud::OtaStage::Available && cs.ota_has_update) {
            lv_obj_set_style_text_color(label_about_ota_, col(t.text_sub), 0);
            lv_label_set_text(label_about_ota_, cs.ota_status.c_str());
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.success), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(0x041A0C), 0);
            lv_label_set_text(label_about_ota_btn_, "下载并更新");
        } else {
            lv_obj_set_style_text_color(label_about_ota_, col(t.text_sub), 0);
            lv_label_set_text(label_about_ota_, cs.ota_status.empty() ? "点击下方按钮检测云端版本" : cs.ota_status.c_str());
            lv_obj_set_style_bg_color(btn_about_ota_, col(t.accent), 0);
            lv_obj_set_style_text_color(label_about_ota_btn_, col(t.accent_fg), 0);
            lv_label_set_text(label_about_ota_btn_, "检查更新");
        }
    }

    if (current_page_ == Page::About && label_about_detail_) {
        const std::string did = watch_config::permanent_device_id();
        std::string text =
            "ESP32-S31 VoCat\n"
            "Watch OS v" + fw + "\n"
            "设备号: " + did + "\n"
            "作者: " + std::string(watch_cloud::kAuthorName) + "\n"
            "GitHub: guok0324/\nesp32-s31-vocat-guoke";
        lv_label_set_text(label_about_detail_, text.c_str());
    }
}

void ScreenSettings::refresh_value_labels()
{
    char buffer[32] = {};

    if (label_theme_value_) {
        set_label_if_changed(label_theme_value_, watch_ui::theme().short_name);
    }
    if (label_sound_value_) {
        snprintf(buffer, sizeof(buffer), "%d%%", current_volume_);
        set_label_if_changed(label_sound_value_, buffer);
    }
    if (label_sound_sub_value_) {
        snprintf(buffer, sizeof(buffer), "%d%%", current_volume_);
        set_label_if_changed(label_sound_sub_value_, buffer);
    }
    if (label_display_value_) {
        snprintf(buffer, sizeof(buffer), "%d%%", current_brightness_);
        set_label_if_changed(label_display_value_, buffer);
    }
    if (label_display_sub_value_) {
        snprintf(buffer, sizeof(buffer), "%d%%", current_brightness_);
        set_label_if_changed(label_display_sub_value_, buffer);
    }
    if (slider_sound_ && lv_slider_get_value(slider_sound_) != current_volume_) {
        lv_slider_set_value(slider_sound_, current_volume_, LV_ANIM_OFF);
    }
    if (slider_display_ && lv_slider_get_value(slider_display_) != current_brightness_) {
        lv_slider_set_value(slider_display_, current_brightness_, LV_ANIM_OFF);
    }
    if (label_wifi_value_) {
        set_label_if_changed(label_wifi_value_, wifi_ssid_.empty() ? "未连接" : "已连接");
    }
    if (label_bt_value_ && sw_bluetooth_) {
        set_label_if_changed(label_bt_value_, lv_obj_has_state(sw_bluetooth_, LV_STATE_CHECKED) ? "已开启" : "已关闭");
    }
    if (label_bt_name_ && !bt_name_.empty()) {
        set_label_if_changed(label_bt_name_, watch_ui::sanitize_text(bt_name_, &font_ui_14).c_str());
    }
}

void ScreenSettings::refresh_wifi_state()
{
    if (!WifiHelper::is_available()) {
        if (label_wifi_detail_) {
            lv_label_set_text(label_wifi_detail_, "无线服务不可用");
        }
        return;
    }

    WifiHelper::call_function_async(WifiHelper::FunctionId::GetConnectedSsid,
    [this](service::FunctionResult && res) {
        std::string ssid;
        if (res.success && res.has_data()) {
            ssid = res.get_data<std::string>();
        }
        Display::get_instance().send_display_task([this, ssid]() {
            wifi_ssid_ = ssid;
            if (label_wifi_value_) {
                lv_label_set_text(label_wifi_value_, wifi_ssid_.empty() ? "未连接" : "已连接");
            }
            if (label_wifi_detail_) {
                std::string text = wifi_ssid_.empty() ? std::string("当前未连接网络\n热点: ") : (std::string("已连接: ") + wifi_ssid_);
                if (wifi_ssid_.empty()) {
                    text += WifiHelper::is_running() ? "ESP-AP-XXXX" : "-";
                }
                lv_label_set_text(label_wifi_detail_, text.c_str());
            }
        });
    });
}

void ScreenSettings::refresh_bluetooth_state()
{
    if (BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::GetState,
        [this](service::FunctionResult && res) {
            bool supported = false;
            bool on = false;
            bool connected = false;
            std::string peer;
            if (res.success && res.has_data()) {
                BtSpeakerHelper::State st{};
                if (BROOKESIA_DESCRIBE_FROM_JSON(res.get_data<boost::json::object>(), st)) {
                    supported = st.is_supported;
                    on = st.is_started || (st.general_state == BtSpeakerHelper::GeneralState::Started);
                    connected = st.is_connected;
                    if (st.connection.has_value()) {
                        peer = !st.connection->name.empty() ? st.connection->name : st.connection->address;
                    }
                }
            }
            Display::get_instance().send_display_task([this, supported, on, connected, peer]() {
                if (sw_bluetooth_) {
                    if (supported && on) {
                        lv_obj_add_state(sw_bluetooth_, LV_STATE_CHECKED);
                    } else {
                        lv_obj_remove_state(sw_bluetooth_, LV_STATE_CHECKED);
                    }
                }
                if (label_bt_value_) {
                    if (!supported) {
                        lv_label_set_text(label_bt_value_, "不可用");
                    } else if (connected && !peer.empty()) {
                        lv_label_set_text(label_bt_value_, watch_ui::sanitize_text(peer, &font_ui_14).c_str());
                    } else if (connected) {
                        lv_label_set_text(label_bt_value_, "已连接");
                    } else {
                        lv_label_set_text(label_bt_value_, on ? "可配对" : "已关闭");
                    }
                }
                if (label_bt_detail_) {
                    if (!supported) {
                        lv_label_set_text(label_bt_detail_, "蓝牙音频暂不可用");
                    } else if (connected) {
                        std::string msg = "已连接: " + (peer.empty() ? std::string("手机设备") : peer) + "\n可在音乐页控制播放";
                        lv_label_set_text(label_bt_detail_, msg.c_str());
                    } else {
                        lv_label_set_text(label_bt_detail_,
                                          on ? "手机搜索并配对\n连接后可直接蓝牙放歌" : "开启后支持手机蓝牙放歌");
                    }
                }
            });
        });
        return;
    }

    if (!is_bluetooth_available_ || !BtHelper::is_running()) {
        if (sw_bluetooth_) {
            lv_obj_remove_state(sw_bluetooth_, LV_STATE_CHECKED);
        }
        if (label_bt_value_) {
            lv_label_set_text(label_bt_value_, "不可用");
        }
        return;
    }

    BtHelper::call_function_async(BtHelper::FunctionId::GetState,
    [this](service::FunctionResult && res) {
        bool supported = false;
        bool on = false;
        if (res.success && res.has_data()) {
            BtHelper::State st{};
            if (BROOKESIA_DESCRIBE_FROM_JSON(res.get_data<boost::json::object>(), st)) {
                supported = st.is_supported;
                on = st.is_started || (st.host_state == BtHelper::HostState::Started);
            }
        }
        Display::get_instance().send_display_task([this, supported, on]() {
            if (sw_bluetooth_) {
                if (supported && on) {
                    lv_obj_add_state(sw_bluetooth_, LV_STATE_CHECKED);
                } else {
                    lv_obj_remove_state(sw_bluetooth_, LV_STATE_CHECKED);
                }
            }
            if (label_bt_value_) {
                lv_label_set_text(label_bt_value_, !supported ? "未启用" : (on ? "已开启" : "已关闭"));
            }
            if (label_bt_detail_) {
                lv_label_set_text(label_bt_detail_,
                                  !supported ? "当前硬件配置未启用蓝牙" : (on ? "可发现, 等待连接" : "蓝牙已关闭"));
            }
        });
    });
}

/* ======================= service plumbing ======================= */

bool ScreenSettings::init_wifi()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(WifiHelper::is_available(), false, "Wifi helper is not available");

    auto general_event_happened_connection = WifiHelper::subscribe_event(
                WifiHelper::EventId::GeneralEventHappened,
    [this](const std::string & event_name, const std::string & general_event, bool is_unexpected) {
        BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
        BROOKESIA_LOGD("Params: event_name(%1%), general_event(%2%), unexpected(%3%)",
                       event_name, general_event, is_unexpected);

        auto send_result = Display::get_instance().send_display_task([this]() {
            refresh_wifi_state();
        });
        BROOKESIA_CHECK_FALSE_EXIT(send_result, "Failed to send wifi state update task");
    });
    service_connections_.push_back(std::move(general_event_happened_connection));

    return true;
}

bool ScreenSettings::init_brightness()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_backlight_available_) {
        BROOKESIA_LOGW("Backlight is not available, skip");
        return true;
    }

    auto brightness_changed_slot = [this](const std::string & event_name, double output_id, const std::string &,
    double brightness) {
        BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
        BROOKESIA_LOGD("Params: event_name(%1%), output_id(%2%), brightness(%3%)", event_name, output_id, brightness);

        if (static_cast<uint32_t>(output_id) != Display::get_instance().display_output_id_) {
            return;
        }
        current_brightness_ = static_cast<int>(brightness);
        auto send_result = Display::get_instance().send_display_task([this]() {
            refresh_value_labels();
        });
        BROOKESIA_CHECK_FALSE_EXIT(send_result, "Failed to send brightness update task");
    };
    brightness_changed_connection_ = DisplayHelper::subscribe_event(
                                         DisplayHelper::EventId::BacklightBrightnessChanged, brightness_changed_slot);
    BROOKESIA_CHECK_FALSE_RETURN(
        brightness_changed_connection_.connected(), false, "Failed to subscribe to brightness changed event"
    );

    return true;
}

bool ScreenSettings::init_volume()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_volume_available_) {
        BROOKESIA_LOGW("Volume is not available, skip");
        return true;
    }

    auto volume_changed_slot = [this](const std::string & event_name, double volume) {
        BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
        BROOKESIA_LOGD("Params: event_name(%1%), volume(%2%)", event_name, volume);

        current_volume_ = static_cast<int>(volume);
        auto send_result = Display::get_instance().send_display_task([this]() {
            refresh_value_labels();
        });
        BROOKESIA_CHECK_FALSE_EXIT(send_result, "Failed to send volume update task");
    };
    volume_changed_connection_ = AudioPlaybackHelper::subscribe_event(
                                     AudioPlaybackHelper::EventId::VolumeChanged, volume_changed_slot);
    BROOKESIA_CHECK_FALSE_RETURN(
        volume_changed_connection_.connected(), false, "Failed to subscribe to volume changed event"
    );

    return true;
}

bool ScreenSettings::init_bluetooth()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (BtSpeakerHelper::is_available()) {
        bt_name_ = watch_config::get().bt_name;
        auto cfg_res = BtSpeakerHelper::call_function_sync<boost::json::object>(
                           BtSpeakerHelper::FunctionId::GetConfig);
        if (cfg_res) {
            BtSpeakerHelper::Config cfg{};
            if (BROOKESIA_DESCRIBE_FROM_JSON(cfg_res.value(), cfg) && !cfg.device.device_name.empty()) {
                bt_name_ = std::move(cfg.device.device_name);
            }
        }
        return true;
    }

    BROOKESIA_CHECK_FALSE_RETURN(is_bluetooth_available_, true, "Bluetooth helper is not available");

    auto get_device_config_result = BtHelper::call_function_sync<boost::json::object>(
                                        BtHelper::FunctionId::GetDeviceConfig
                                    );
    if (get_device_config_result) {
        BtHelper::DeviceConfig cfg{};
        if (BROOKESIA_DESCRIBE_FROM_JSON(get_device_config_result.value(), cfg)) {
            bt_name_ = std::move(cfg.device_name);
            if (bt_name_.size() > 48) {
                bt_name_.resize(48);
            }
        }
    }

    return true;
}

bool ScreenSettings::init_agent()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    return true;
}

bool ScreenSettings::init_reset()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    return true;
}

bool ScreenSettings::enter_process_brightness()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_backlight_available_ || !DisplayHelper::is_running()) {
        BROOKESIA_LOGW("Backlight is not available, skip");
        return true;
    }

    DisplayHelper::call_function_async(
        DisplayHelper::FunctionId::GetBacklightBrightness,
        Display::get_instance().display_output_id_,
        [this](service::FunctionResult && res) {
            if (res.success && res.has_data()) {
                int val = static_cast<int>(res.get_data<double>());
                Display::get_instance().send_display_task([this, val]() {
                    current_brightness_ = val;
                    refresh_value_labels();
                });
            }
        });

    return true;
}

bool ScreenSettings::enter_process_volume()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_volume_available_ || !AudioPlaybackHelper::is_running()) {
        BROOKESIA_LOGW("Volume is not available, skip");
        return true;
    }

    AudioPlaybackHelper::call_function_async(
        AudioPlaybackHelper::FunctionId::GetVolume,
        [this](service::FunctionResult && res) {
            if (res.success && res.has_data()) {
                int val = static_cast<int>(res.get_data<double>());
                Display::get_instance().send_display_task([this, val]() {
                    current_volume_ = val;
                    refresh_value_labels();
                });
            }
        });

    return true;
}

bool ScreenSettings::enter_process_agent()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    // Keep the agent sleeping (never Suspend, which tears down/rebuilds audio pipeline).
    auto agent_general_event_slot =
    [this](const std::string & event_name, const std::string & event_str, bool is_unexpected) {
        (void)event_name;
        (void)is_unexpected;
        BROOKESIA_LOG_TRACE_GUARD();

        AgentHelper::GeneralEvent event_enum = AgentHelper::GeneralEvent::Max;
        auto parse_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(event_str, event_enum);
        BROOKESIA_CHECK_FALSE_EXIT(parse_result, "Failed to parse agent general event: %1%", event_str);

        if (event_enum == AgentHelper::GeneralEvent::Started) {
            AgentHelper::call_function_async(
                AgentHelper::FunctionId::TriggerGeneralAction,
                BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep)
            );
        }
    };
    agent_general_event_connection_ = AgentHelper::subscribe_event(
                                          AgentHelper::EventId::GeneralEventHappened, agent_general_event_slot
                                      );
    BROOKESIA_CHECK_FALSE_RETURN(
        agent_general_event_connection_.connected(), false, "Failed to subscribe to agent general event happened event"
    );

    return true;
}

bool ScreenSettings::exit_process_agent()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    agent_general_event_connection_.disconnect();

    // Returning to Emote/Launcher is managed by Display's transition callback
    // and ScreenEmote::on_enter(). Sending Activate unconditionally here caused
    // "No transition for action 'Activate' in state 'Slept'".
    return true;
}

/* ======================= debug screenshot ======================= */

void ScreenSettings::dump_screenshot()
{
    dump_screen_jpeg("SHOT");
}
