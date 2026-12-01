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

/* The following WiFi credentials are used for CI test. Please ignore them if you are not running CI test. */
#if defined(CI_TEST_WIFI_2_4G_AP1_SSID) && defined(CI_TEST_WIFI_2_4G_AP1_PSW)
#  define CI_TEST_WIFI_ENABLED 1
#else
#  define CI_TEST_WIFI_ENABLED 0
#endif

using namespace esp_brookesia;

using WifiHelper = service::helper::Wifi;

constexpr uint32_t WIFI_DO_SOFTAP_PROVISION_START_TIMEOUT_MS = 1000;
constexpr uint32_t WIFI_DO_SOFTAP_PROVISION_STOP_TIMEOUT_MS = 1000;

static bool get_wifi_softap_params(WifiHelper::SoftApParams &softap_params);

bool WifiProvisioning::init(const Config &config)
{
    BROOKESIA_CHECK_FALSE_RETURN(!is_initialized_.load(), false, "Already initialized");
    BROOKESIA_CHECK_FALSE_RETURN(config.task_scheduler != nullptr, false, "Invalid task scheduler");
    BROOKESIA_CHECK_FALSE_RETURN(WifiHelper::is_available(), false, "WiFi service not available");

    auto &service_manager = service::ServiceManager::get_instance();
    auto binding = service_manager.bind(WifiHelper::get_name().data());
    BROOKESIA_CHECK_FALSE_RETURN(binding.is_valid(), false, "Failed to bind WiFi service");

    service_bindings_.push_back(std::move(binding));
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
        if (!get_aps_result) {
            BROOKESIA_LOGE("Failed to get connected APs: %1%", get_aps_result.error());
            return;
        }

        std::vector<WifiHelper::ConnectApInfo> saved_aps;
        auto parse_result = BROOKESIA_DESCRIBE_FROM_JSON(get_aps_result.value(), saved_aps);
        BROOKESIA_CHECK_FALSE_EXIT(parse_result, "Failed to parse connected APs");

        if (saved_aps.empty()) {
            BROOKESIA_LOGI("No saved AP; WLAN setup is available on the watch");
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
    config_.task_scheduler->post_periodic([this]() -> bool {
        if (!WifiHelper::is_available() || !WifiHelper::is_running()) {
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
    }, 15000);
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

void WifiProvisioning::start_softap_provision_flow()
{
    auto post_stop_softap_provision = [this]() {
        active_conn_.reset();
        auto stop_result = WifiHelper::call_function_sync(
                               WifiHelper::FunctionId::TriggerSoftApProvisionStop,
                               service::helper::Timeout(WIFI_DO_SOFTAP_PROVISION_STOP_TIMEOUT_MS)
                           );
        if (!stop_result) {
            BROOKESIA_LOGE("Failed to stop SoftAP provision: %1%", stop_result.error());
        }
    };

    auto on_softap_general_event = [this, post_stop_softap_provision](
    const std::string &, const std::string & event, bool) {
        if (event == BROOKESIA_DESCRIBE_TO_STR(WifiHelper::GeneralEvent::Connected)) {
            BROOKESIA_LOGI("WiFi connected via SoftAP provisioning");
            config_.task_scheduler->post(post_stop_softap_provision);
        }
    };

    auto conn = WifiHelper::subscribe_event(WifiHelper::EventId::GeneralEventHappened, on_softap_general_event);
    active_conn_ = std::make_shared<service::EventRegistry::SignalConnection>(std::move(conn));

    auto provision_start_result = WifiHelper::call_function_sync(
                                      WifiHelper::FunctionId::TriggerSoftApProvisionStart,
                                      service::helper::Timeout(WIFI_DO_SOFTAP_PROVISION_START_TIMEOUT_MS)
                                  );
    if (!provision_start_result) {
        BROOKESIA_LOGE("Failed to start SoftAP provision: %1%", provision_start_result.error());
        active_conn_.reset();
        return;
    }

    WifiHelper::SoftApParams softap_params;
    if (get_wifi_softap_params(softap_params)) {
        BROOKESIA_LOGW(
            "\nSoftAP provisioning started. Connect to '%1%' (password: '%2%') to provision WiFi\n",
            softap_params.ssid, softap_params.password
        );
    }
}

static bool get_wifi_softap_params(WifiHelper::SoftApParams &softap_params)
{
    auto get_result = WifiHelper::call_function_sync<boost::json::object>(
                          WifiHelper::FunctionId::GetSoftApParams
                      );
    BROOKESIA_CHECK_FALSE_RETURN(
        get_result, false, "Failed to get SoftAP params: %1%", get_result.error()
    );

    return BROOKESIA_DESCRIBE_FROM_JSON(get_result.value(), softap_params);
}
