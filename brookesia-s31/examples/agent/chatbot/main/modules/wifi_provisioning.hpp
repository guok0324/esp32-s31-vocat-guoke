/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <vector>
#include "brookesia/service_manager/event/registry.hpp"
#include "brookesia/service_manager/service/manager.hpp"

class WifiProvisioning {
public:
    struct Config {
        std::shared_ptr<esp_brookesia::lib_utils::TaskScheduler> task_scheduler;
    };

    static WifiProvisioning &get_instance()
    {
        static WifiProvisioning instance;
        return instance;
    }

    bool init(const Config &config);

    bool is_initialized() const
    {
        return is_initialized_.load();
    }

    bool start();
    void show_qr_setup();
    void show_first_setup_if_needed();
    bool setup_open() const { return setup_visible_.load(); }
    bool portal_using_http_port() const { return portal_owns_http_port_.load(); }
    void close_setup_page();
    bool finish_first_manual_setup() { return first_manual_setup_.exchange(false); }

private:
    WifiProvisioning() = default;
    ~WifiProvisioning() = default;
    WifiProvisioning(const WifiProvisioning &) = delete;
    WifiProvisioning &operator=(const WifiProvisioning &) = delete;

    // Start STA flow: subscribe → trigger Start → handle Connected/Disconnected events
    void start_sta_connect_flow();
    void start_softap_provision_flow();
    void stop_softap_provision_flow();
    void resume_lan_console();
    void show_setup_page(bool qr);
    // Periodic background check to auto-reconnect saved APs when Wi-Fi is ON but disconnected
    void start_auto_reconnect_watchdog();

    std::atomic<bool> is_initialized_{false};
    std::atomic<bool> reconnect_in_flight_{false};
    std::atomic<bool> watchdog_started_{false};
    std::atomic<bool> scan_running_{false};
    std::atomic<bool> first_setup_pending_{false};
    std::atomic<bool> first_manual_setup_{false};
    std::atomic<bool> hotspot_requested_{false};
    std::atomic<bool> hotspot_started_{false};
    std::atomic<bool> hotspot_radio_ready_{false};
    std::atomic<bool> portal_owns_http_port_{false};
    std::atomic<uint32_t> hotspot_generation_{0};
    std::atomic<bool> setup_visible_{false};
    Config config_{};
    // Holds the active event subscription; reset() to unsubscribe
    std::shared_ptr<esp_brookesia::service::EventRegistry::SignalConnection> active_conn_;
    std::shared_ptr<esp_brookesia::service::EventRegistry::SignalConnection> scan_state_conn_;
    std::vector<esp_brookesia::service::ServiceBinding> service_bindings_;
    esp_brookesia::service::EventRegistry::SignalConnection provision_events_;
};
