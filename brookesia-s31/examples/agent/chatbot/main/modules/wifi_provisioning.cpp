/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define BROOKESIA_LOG_TAG "WifiProvisioning"
#include "brookesia/lib_utils.hpp"
#include "brookesia/service_manager.hpp"
#include "brookesia/service_helper/network/wifi.hpp"
#include "wifi_provisioning.hpp"
#include "display/display.hpp"
#include "display/ui/ui_widgets.hpp"
#include "display/ui/ui_theme.hpp"
#include "cloud/intercom.hpp"
#include "web/web_console.hpp"

/* The following WiFi credentials are used for CI test. Please ignore them if you are not running CI test. */
#if defined(CI_TEST_WIFI_2_4G_AP1_SSID) && defined(CI_TEST_WIFI_2_4G_AP1_PSW)
#  define CI_TEST_WIFI_ENABLED 1
#else
#  define CI_TEST_WIFI_ENABLED 0
#endif

using namespace esp_brookesia;

using WifiHelper = service::helper::Wifi;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;

namespace {
constexpr const char *kProvisionSsid = "ESP-VoCat-S31";
constexpr const char *kProvisionPassword = "88888888";
lv_obj_t *setup_page = nullptr;
lv_obj_t *setup_status = nullptr;
lv_obj_t *setup_exit = nullptr;
bool was_emote = false;
}

bool WifiProvisioning::init(const Config &config)
{
    BROOKESIA_CHECK_FALSE_RETURN(!is_initialized_.load(), false, "Already initialized");
    BROOKESIA_CHECK_FALSE_RETURN(config.task_scheduler != nullptr, false, "Invalid task scheduler");
    BROOKESIA_CHECK_FALSE_RETURN(WifiHelper::is_available(), false, "WiFi service not available");

    auto &service_manager = service::ServiceManager::get_instance();
    auto binding = service_manager.bind(WifiHelper::get_name().data());
    BROOKESIA_CHECK_FALSE_RETURN(binding.is_valid(), false, "Failed to bind WiFi service");

    service_bindings_.push_back(std::move(binding));
    provision_events_ = WifiHelper::subscribe_event(WifiHelper::EventId::SoftApEventHappened,
        [this](const std::string &, const std::string &event) {
            if (event == "Started") {
                hotspot_radio_ready_.store(true);
                return;
            }
            if (event != "Stopped" || !hotspot_started_.exchange(false)) return;
            config_.task_scheduler->post([this]() { resume_lan_console(); });
            const auto generation = hotspot_generation_.load();
            Display::get_instance().send_display_task([this, generation]() {
                if (hotspot_generation_.load() != generation) return;
                if (!hotspot_requested_.exchange(false) || !setup_page) return;
                close_setup_page();
            });
        });
    config_ = config;
    is_initialized_.store(true);

    return true;
}

bool WifiProvisioning::start()
{
    BROOKESIA_CHECK_FALSE_RETURN(is_initialized_.load(), false, "Not initialized");

    auto run_connect_or_provision = [this]() {
        auto get_aps_result = WifiHelper::call_function_sync<boost::json::array>(
                                  WifiHelper::FunctionId::GetConnectedAps
                              );
        std::vector<WifiHelper::ConnectApInfo> saved_aps;
        const bool known = get_aps_result && BROOKESIA_DESCRIBE_FROM_JSON(get_aps_result.value(), saved_aps);
        if (!known) BROOKESIA_LOGW("Unable to read saved APs; starting station and provisioning UI");
        if (!known || saved_aps.empty()) {
            first_setup_pending_.store(true);
            Display::get_instance().send_display_task([this]() { show_first_setup_if_needed(); });
        }

        start_sta_connect_flow();
        start_auto_reconnect_watchdog();
    };

    return config_.task_scheduler->post(std::move(run_connect_or_provision));
}

void WifiProvisioning::start_auto_reconnect_watchdog()
{
    if (!config_.task_scheduler) {
        return;
    }
    if (!scan_state_conn_) {
        auto conn = WifiHelper::subscribe_event(
            WifiHelper::EventId::ScanStateChanged,
            [this](const std::string &, bool is_running) {
                scan_running_.store(is_running, std::memory_order_release);
            });
        scan_state_conn_ = std::make_shared<service::EventRegistry::SignalConnection>(std::move(conn));
    }
    /* Every 15 seconds: if Wi-Fi radio is ON (Started / Disconnected, NOT Stopped / Connecting / Connected)
       and not already scanning, scan for available saved APs so ServiceWifi picks the strongest signal. */
    if (watchdog_started_.exchange(true)) return;
    if (!config_.task_scheduler->post_periodic([this]() -> bool {
        if (hotspot_requested_.load() || !WifiHelper::is_available() || !WifiHelper::is_running()) {
            return true;
        }
        if (scan_running_.load(std::memory_order_acquire)) {
            return true;
        }
        if (reconnect_in_flight_.exchange(true, std::memory_order_acq_rel)) {
            return true;
        }
        const bool state_requested = WifiHelper::call_function_async(
            WifiHelper::FunctionId::GetGeneralState,
            [this](service::FunctionResult && res) {
                if (!res.success || !res.has_data()) {
                    reconnect_in_flight_.store(false, std::memory_order_release);
                    return;
                }
                const auto &st = res.get_data<std::string>();
                /* Only retry when radio is up and idle/disconnected (respect user manually turning Wi-Fi off). */
                if (st != "Started" && st != "Disconnected") {
                    reconnect_in_flight_.store(false, std::memory_order_release);
                    return;
                }
                if (scan_running_.load(std::memory_order_acquire)) {
                    reconnect_in_flight_.store(false, std::memory_order_release);
                    return;
                }
                const bool aps_requested = WifiHelper::call_function_async(
                    WifiHelper::FunctionId::GetConnectedAps,
                    [this](service::FunctionResult && aps_res) {
                        bool has_saved = false;
                        if (aps_res.success && aps_res.has_data()) {
                            std::vector<WifiHelper::ConnectApInfo> saved;
                            if (BROOKESIA_DESCRIBE_FROM_JSON(aps_res.get_data<boost::json::array>(), saved)) {
                                has_saved = !saved.empty();
                            }
                        }
                        if (has_saved) {
                            BROOKESIA_LOGI("WiFi watchdog: scanning for strongest available saved AP...");
                            if (WifiHelper::call_function_async(
                                WifiHelper::FunctionId::TriggerScanStart,
                                [this](service::FunctionResult &&) {
                                    reconnect_in_flight_.store(false, std::memory_order_release);
                                })) {
                                return;
                            }
                        }
                        reconnect_in_flight_.store(false, std::memory_order_release);
                    });
                if (!aps_requested) reconnect_in_flight_.store(false, std::memory_order_release);
            });
        if (!state_requested) reconnect_in_flight_.store(false, std::memory_order_release);
        return true;
    }, 15000)) watchdog_started_.store(false);
}

void WifiProvisioning::start_sta_connect_flow()
{
    auto post_reset_active_conn = [this]() {
        active_conn_.reset();
    };

    /* Do NOT automatically switch to SoftAP provisioning when saved APs exist!
       SvcWiFi already loads LastAp first, retries 3 times, and iterates saved APs.
       Previously, switching to SoftAP on the first transient Disconnected caused
       TriggerSoftApProvisionStop to disconnect the STA right after it connected. */
    auto on_sta_general_event = [this, post_reset_active_conn](
    const std::string &, const std::string & event, bool) {
        if (event == BROOKESIA_DESCRIBE_TO_STR(WifiHelper::GeneralEvent::Connected)) {
            BROOKESIA_LOGI("WiFi connected to saved AP");
            config_.task_scheduler->post(post_reset_active_conn);
        }
    };

    auto conn = WifiHelper::subscribe_event(WifiHelper::EventId::GeneralEventHappened, on_sta_general_event);
    active_conn_ = std::make_shared<service::EventRegistry::SignalConnection>(std::move(conn));

#if CI_TEST_WIFI_ENABLED
    auto set_connect_ap_result = WifiHelper::call_function_sync(
                                     WifiHelper::FunctionId::SetConnectAp,
                                     CI_TEST_WIFI_2_4G_AP1_SSID,
                                     CI_TEST_WIFI_2_4G_AP1_PSW
                                 );
    if (!set_connect_ap_result) {
        BROOKESIA_LOGE("Failed to set connect AP: %1%", set_connect_ap_result.error());
    }
#endif

    auto start_result = WifiHelper::call_function_sync(
                            WifiHelper::FunctionId::TriggerGeneralAction,
                            BROOKESIA_DESCRIBE_TO_STR(WifiHelper::GeneralAction::Start)
                        );
    if (!start_result) {
        BROOKESIA_LOGE("Failed to trigger WiFi start: %1%", start_result.error());
        active_conn_.reset();
    }
}

void WifiProvisioning::show_first_setup_if_needed()
{
    auto &display = Display::get_instance();
    if (!display.booting() && first_setup_pending_.exchange(false)) {
        show_setup_page(false);
        ESP_LOGI("WifiProvision", "First Wi-Fi setup shown");
    }
}

void WifiProvisioning::show_qr_setup()
{
    if (watch_intercom::foreground_call()) return;
    show_setup_page(true);
}

void WifiProvisioning::close_setup_page()
{
    if (!setup_page) return;
    lv_obj_delete(setup_page);
    setup_page = setup_status = setup_exit = nullptr;
    setup_visible_.store(false);
    if (was_emote) Display::get_instance().force_lvgl_overlay(false);
    was_emote = false;
    if (hotspot_requested_.exchange(false)) {
        const auto generation = hotspot_generation_.load();
        if (!config_.task_scheduler->post([this, generation]() {
            if (hotspot_generation_.load() == generation) stop_softap_provision_flow();
        })) ESP_LOGE("WifiProvision", "Could not schedule hotspot shutdown");
    }
}

void WifiProvisioning::show_setup_page(bool qr)
{
    if (qr && hotspot_requested_.exchange(true)) return;
    if (qr) hotspot_generation_.fetch_add(1);
    if (setup_page) {
        lv_obj_delete(setup_page);
    } else {
        was_emote = Display::get_instance().current_screen_name() == "Emote";
        if (was_emote) Display::get_instance().force_lvgl_overlay(true);
    }
    setup_visible_.store(true);
    const auto &theme = watch_ui::theme();
    setup_page = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(setup_page);
    lv_obj_set_size(setup_page, 360, 360);
    lv_obj_add_flag(setup_page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(setup_page, LV_OBJ_FLAG_SCROLLABLE);
    watch_ui::apply_screen_bg(setup_page);

    auto *title = lv_label_create(setup_page);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(theme.text), 0);
    lv_label_set_text(title, qr ? "二维码配网" : "连接 Wi-Fi");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 51);

    auto add_button = [&](const char *text, int y, bool primary, lv_event_cb_t cb) {
        auto *button = watch_ui::create_solid_pill(setup_page, text,
            primary ? theme.accent : theme.surface_hi, primary ? theme.accent_fg : theme.text, 208, 48);
        lv_obj_align(button, LV_ALIGN_TOP_MID, 0, y);
        lv_obj_add_event_cb(button, cb, LV_EVENT_SHORT_CLICKED, this);
        return button;
    };
    setup_exit = add_button(qr ? "退出配网" : "稍后", qr ? 269 : 261, false, [](lv_event_t *e) {
        static_cast<WifiProvisioning *>(lv_event_get_user_data(e))->close_setup_page();
    });
    lv_obj_add_event_cb(setup_page, [](lv_event_t *e) {
        auto *input = lv_indev_active();
        if (input && lv_indev_get_gesture_dir(input) == LV_DIR_RIGHT) {
            lv_indev_wait_release(input);
            static_cast<WifiProvisioning *>(lv_event_get_user_data(e))->close_setup_page();
        }
    }, LV_EVENT_GESTURE, this);

    if (!qr) {
        add_button("二维码配网", 122, true, [](lv_event_t *e) {
            static_cast<WifiProvisioning *>(lv_event_get_user_data(e))->show_qr_setup();
        });
        add_button("输入 Wi-Fi 密码", 184, false, [](lv_event_t *e) {
            auto *self = static_cast<WifiProvisioning *>(lv_event_get_user_data(e));
            self->first_manual_setup_.store(true);
            self->close_setup_page();
            Display::get_instance().trigger_ui_action("OpenWifiList");
        });
        return;
    }

    setup_status = lv_label_create(setup_page);
    lv_obj_set_width(setup_status, 220);
    lv_label_set_long_mode(setup_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(setup_status, &font_ui_14, 0);
    lv_obj_set_style_text_color(setup_status, lv_color_hex(theme.text), 0);
    lv_obj_set_style_text_align(setup_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(setup_status, "正在打开热点");
    lv_obj_align(setup_status, LV_ALIGN_CENTER, 0, 0);
    const auto generation = hotspot_generation_.load();
    if (!config_.task_scheduler->post([this, generation]() {
        if (hotspot_generation_.load() == generation) start_softap_provision_flow();
    })) {
        hotspot_requested_.store(false);
        ESP_LOGE("WifiProvision", "Could not schedule hotspot startup");
        lv_label_set_text(setup_status, "热点开启失败，请退出后重试");
    }
}

void WifiProvisioning::start_softap_provision_flow()
{
    if (!hotspot_requested_.load()) return;
    const auto generation = hotspot_generation_.load();
    auto report_failure = [this, generation](const char *message) {
        Display::get_instance().send_display_task([this, generation, message]() {
            if (hotspot_generation_.load() == generation && setup_status) {
                lv_label_set_text(setup_status, message);
            }
        });
    };
    hotspot_radio_ready_.store(false);
    portal_owns_http_port_.store(true);
    if (!web::WebConsole::get_instance().stop()) {
        ESP_LOGE("WifiProvision", "LAN HTTP server kept the provisioning port");
        resume_lan_console();
        report_failure("局域网服务繁忙，请退出后重试");
        return;
    }

    WifiHelper::SoftApParams params;
    params.ssid = kProvisionSsid;
    params.password = kProvisionPassword;
    auto configured = WifiHelper::call_function_sync(WifiHelper::FunctionId::SetSoftApParams,
        BROOKESIA_DESCRIBE_TO_JSON(params).as_object());
    if (!configured) {
        ESP_LOGE("WifiProvision", "SetSoftApParams failed: %s", configured.error().c_str());
        resume_lan_console();
        report_failure("热点配置失败，请退出后重试");
        return;
    }
    auto started = WifiHelper::call_function_sync(WifiHelper::FunctionId::TriggerSoftApProvisionStart,
        service::helper::Timeout(8000));
    if (!started) {
        ESP_LOGE("WifiProvision", "SoftAP provision start failed: %s", started.error().c_str());
        stop_softap_provision_flow();
        report_failure("热点开启失败，请退出后重试");
        return;
    }

    hotspot_started_.store(true);
    if (!hotspot_requested_.load() || hotspot_generation_.load() != generation) {
        stop_softap_provision_flow();
        return;
    }
    const auto readback = WifiHelper::call_function_sync<boost::json::object>(WifiHelper::FunctionId::GetSoftApParams);
    if (!readback || !BROOKESIA_DESCRIBE_FROM_JSON(readback.value(), params) ||
            params.ssid != kProvisionSsid || params.password != kProvisionPassword) {
        stop_softap_provision_flow();
        Display::get_instance().send_display_task([this, generation]() {
            if (hotspot_generation_.load() == generation && setup_status) {
                lv_label_set_text(setup_status, "热点配置失败，请退出后重试");
            }
        });
        return;
    }
    auto render_code = [this, params, generation]() {
        if (!setup_status || !hotspot_requested_.load() || hotspot_generation_.load() != generation) return;
        auto *code = lv_qrcode_create(setup_page);
        lv_qrcode_set_size(code, 112);
        lv_qrcode_set_quiet_zone(code, true);
        const std::string payload = "WIFI:T:WPA;S:" + params.ssid + ";P:" + params.password + ";;";
        if (lv_qrcode_update(code, payload.data(), payload.size()) != LV_RESULT_OK) {
            lv_obj_delete(code);
            lv_label_set_text(setup_status, "二维码生成失败，请退出后重试");
            return;
        }
        lv_label_set_text_fmt(setup_status, "热点  %s", params.ssid.c_str());
        lv_obj_align(setup_status, LV_ALIGN_TOP_MID, 0, 78);
        lv_obj_align(code, LV_ALIGN_TOP_MID, 0, 120);
        const auto &theme = watch_ui::theme();
        auto *password_label = lv_label_create(setup_page);
        lv_obj_set_style_text_font(password_label, &font_ui_14, 0);
        lv_obj_set_style_text_color(password_label, lv_color_hex(theme.text), 0);
        lv_label_set_text_fmt(password_label, "密码  %s", params.password.c_str());
        lv_obj_align(password_label, LV_ALIGN_TOP_MID, 0, 99);
        lv_obj_add_flag(password_label, LV_OBJ_FLAG_HIDDEN);

        auto *hint = lv_label_create(setup_page);
        lv_obj_set_style_text_font(hint, &font_ui_14, 0);
        lv_obj_set_style_text_color(hint, lv_color_hex(theme.text_sub), 0);
        lv_label_set_text(hint, "打开 192.168.4.1");
        lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 241);

        auto *password_button = watch_ui::create_solid_pill(setup_page, "密码", theme.surface_hi, theme.text, 96, 48);
        lv_obj_align(password_button, LV_ALIGN_TOP_MID, 55, 269);
        lv_obj_set_width(setup_exit, 104);
        lv_obj_align(setup_exit, LV_ALIGN_TOP_MID, -55, 269);
        lv_obj_add_event_cb(password_button, [](lv_event_t *event) {
            auto *label = static_cast<lv_obj_t *>(lv_event_get_user_data(event));
            lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
        }, LV_EVENT_SHORT_CLICKED, password_label);
    };
    auto wait_for_radio = [this, generation, render_code, attempts = 0]() mutable -> bool {
        if (!hotspot_requested_.load() || hotspot_generation_.load() != generation) return false;
        if (hotspot_radio_ready_.load()) {
            Display::get_instance().send_display_task(render_code);
            return false;
        }
        if (++attempts < 40) return true;
        stop_softap_provision_flow();
        Display::get_instance().send_display_task([this, generation]() {
            if (hotspot_generation_.load() == generation && setup_status) {
                lv_label_set_text(setup_status, "热点开启超时，请退出后重试");
            }
        });
        return false;
    };
    if (!config_.task_scheduler->post_periodic(std::move(wait_for_radio), 200)) {
        ESP_LOGE("WifiProvision", "Could not wait for the hotspot radio");
        stop_softap_provision_flow();
        report_failure("热点开启失败，请退出后重试");
    }
}

void WifiProvisioning::stop_softap_provision_flow()
{
    hotspot_started_.store(false);
    auto stopped = WifiHelper::call_function_sync(
        WifiHelper::FunctionId::TriggerSoftApProvisionStop, service::helper::Timeout(8000));
    if (!stopped) {
        BROOKESIA_LOGW("Retrying to stop the provisioning hotspot");
        const auto generation = hotspot_generation_.load();
        config_.task_scheduler->post_delayed([this, generation]() {
            if (hotspot_generation_.load() == generation && portal_owns_http_port_.load()) {
                if (WifiHelper::call_function_sync(WifiHelper::FunctionId::TriggerSoftApProvisionStop)) {
                    resume_lan_console();
                }
            }
        }, 1000);
    } else {
        resume_lan_console();
    }
}

void WifiProvisioning::resume_lan_console()
{
    if (hotspot_started_.load()) return;
    portal_owns_http_port_.store(false);
    const auto state = WifiHelper::call_function_sync<std::string>(WifiHelper::FunctionId::GetGeneralState);
    if (state && *state == "Connected") web::WebConsole::get_instance().start();
}
