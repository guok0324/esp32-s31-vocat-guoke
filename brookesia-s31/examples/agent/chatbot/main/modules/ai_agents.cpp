/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "boost/format.hpp"
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/lib_utils/function_guard.hpp"
#include "brookesia/service_manager.hpp"
#include "brookesia/service_helper.hpp"
#include "brookesia/mcp_utils/mcp_utils.hpp"
#include "brookesia/hal_adaptor/audio/device.hpp"
#include "brookesia/hal_interface.hpp"
#include "brookesia/expression_emote.hpp"
#include "brookesia/service_helper/media/bt_speaker.hpp"
#include "private/utils.hpp"
#include "modules/display/display.hpp"
#include "modules/display/screens/netease.hpp"
#include "modules/media/netease_cache.hpp"
#include "modules/general_services.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/power/battery.hpp"
#include "modules/camera_preview.hpp"
#include "modules/camera_capture.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/media/music_session.hpp"
#include "modules/storage/storage_manager.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/memo/memo_manager.hpp"
#include "modules/weather/weather_service.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/web/web_console.hpp"
#include "ai_agents.hpp"
#include "wifi_provisioning.hpp"
#include "modules/cloud/intercom.hpp"

using namespace esp_brookesia;

using AgentHelper = esp_brookesia::service::helper::AgentManager;
using CozeHelper = esp_brookesia::service::helper::Coze;
using OpenaiHelper = esp_brookesia::service::helper::Openai;
using XiaoZhiHelper = esp_brookesia::service::helper::XiaoZhi;
using EmoteHelper = esp_brookesia::service::helper::ExpressionEmote;
using AudioHelper = esp_brookesia::service::helper::Audio;
using AudioPlaybackHelper = esp_brookesia::service::helper::AudioPlayback;
using DisplayHelper = esp_brookesia::service::helper::Display;
using BtSpeakerHelper = esp_brookesia::service::helper::BtSpeaker;
using WifiHelper = esp_brookesia::service::helper::Wifi;
using DeviceHelper = esp_brookesia::service::helper::Device;
using VideoHelper = esp_brookesia::service::helper::Video;
using VideoEncoderHelper = esp_brookesia::service::helper::VideoEncoder<0>;
using VideoDecoderHelper = esp_brookesia::service::helper::VideoDecoder<0>;

static std::atomic<bool> s_conversation_enabled{true};
static std::atomic<bool> s_agent_activated_once{false};
static std::atomic<bool> s_hold_emoji_after_navigation{false};
static std::atomic<bool> s_pending_agent_restart{false};
// Binding/activation is not a live session. Sleep is only legal after Start.
static std::atomic<bool> s_agent_started{false};
static std::atomic<bool> s_agent_awake{false};
static std::atomic<bool> s_agent_speaking{false};
static std::atomic<bool> s_has_agent_speech_text{false};
static std::atomic<int64_t> s_last_start_us{0};
static constexpr int64_t kPostStartWakeupSuppressUs = 3000000LL; // 3 s

void ai_agents_set_conversation_enabled(bool enabled)
{
    if (!enabled) {
        s_hold_emoji_after_navigation.store(true);
    }
    s_conversation_enabled.store(enabled);
}

bool ai_agents_should_resume()
{
    return s_pending_agent_restart.load() && !s_agent_started.load() &&
           s_conversation_enabled.load() &&
           !esp_brookesia::hal::AudioDevice::get_instance().is_voice_capture_active();
}

void ai_agents_sleep_after_navigation()
{
    if (s_agent_started.load() && !s_conversation_enabled.load()) {
        AgentHelper::call_function_async(AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
    }
}

namespace {

constexpr const char *CAMERA_OPEN_TOOL_NAME = "Camera.Open";
constexpr const char *CAMERA_CLOSE_TOOL_NAME = "Camera.Close";
constexpr const char *CAMERA_TAKE_PHOTO_TOOL_NAME = "Camera.TakePhoto";
constexpr const char *CAMERA_INSPECT_TOOL_NAME = "Camera.Inspect";
constexpr const char *CAMERA_TOOL_PARAM_QUESTION = "Question";
constexpr const char *CAMERA_DEFAULT_QUESTION = "请简要描述这张刚拍下来的照片。";
constexpr uint16_t CAMERA_PREVIEW_WIDTH = 640;
constexpr uint16_t CAMERA_PREVIEW_HEIGHT = 480;
constexpr uint8_t CAMERA_PHOTO_FPS = 15;
constexpr uint8_t CAMERA_V4L2_BUFFER_COUNT = 2;
constexpr uint32_t CAMERA_FETCH_TIMEOUT_MS = 5000;
constexpr uint32_t CAMERA_EXPLAIN_TIMEOUT_MS = 15000;
constexpr uint32_t CAMERA_UI_READY_TIMEOUT_MS = 4500;
constexpr int CAMERA_SINK_INDEX = 0;

using CameraDeviceInfo = DeviceHelper::CameraDeviceInfos::value_type;

std::mutex camera_mutex;
std::mutex camera_mcp_mutex;
std::mutex camera_frame_mutex;
std::condition_variable camera_frame_cv;
std::vector<uint8_t> camera_frame_data;
bool camera_frame_ready = false;
bool camera_video_encoder_started = false;
std::atomic_bool camera_video_decoder_started = false;
std::atomic_bool camera_preview_enabled = false;
std::mutex camera_preview_mutex;
std::vector<uint8_t> camera_preview_frame;
uint32_t camera_preview_frame_seq = 0;
service::ServiceBinding camera_video_encoder_binding;

static void show_emote_system_hint(const std::string &message)
{
    if (message.empty() || !EmoteHelper::is_available()) {
        return;
    }
    EmoteHelper::call_function_async(
        EmoteHelper::FunctionId::SetEventMessage,
        BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System),
        message
    );
}

static std::string to_lower_ascii(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c));
    }
    return out;
}

static std::string app_id_to_cn_hint(const std::string &raw_app_id)
{
    std::string key;
    key.reserve(raw_app_id.size());
    for (unsigned char c : raw_app_id) {
        if (c == ' ' || c == '-' || c == '_') continue;
        key.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c));
    }
    if (key == "camera" || key == "cam" || key == "相机" || key == "摄像头") return "正在打开摄像头...";
    if (key == "music" || key == "音乐" || key == "播放器") return "打开音乐中";
    if (key == "album" || key == "gallery" || key == "photos" || key == "相册") return "打开相册中";
    if (key == "files" || key == "file" || key == "文件" || key == "文件管理") return "打开文件中";
    if (key == "timer" || key == "stopwatch" || key == "计时" || key == "计时器" || key == "倒计时") return "打开计时器中";
    if (key == "game" || key == "2048" || key == "游戏") return "打开游戏中";
    if (key == "settings" || key == "setting" || key == "设置") return "打开设置中";
    if (key == "wifi" || key == "wlan" || key == "网络" || key == "无线网络") return "打开WiFi中";
    if (key == "about" || key == "硬件" || key == "关于") return "打开关于中";
    if (key == "launcher" || key == "apps" || key == "桌面" || key == "应用") return "打开桌面中";
    if (key == "controlcenter" || key == "cc" || key == "控制中心") return "打开控制中心中";
    if (key == "emote" || key == "home" || key == "表情" || key == "主页") return "返回表情页";
    if (key == "alarm" || key == "alarms" || key == "闹钟") return "打开闹钟中";
    if (key == "weather" || key == "天气") return "打开天气中";
    if (key == "notifications" || key == "notify" || key == "通知") return "打开通知中心";
    if (key == "minusone" || key == "minus1" || key == "负一屏") return "打开负一屏";
    return "打开应用中";
}

static std::string translate_agent_speaking_text(const std::string &text)
{
    if (text.empty()) {
        return text;
    }
    const std::string low = to_lower_ascii(text);
    const bool looks_like_mcp =
        (!low.empty() && low[0] == '%') ||
        (low.find("custom.") != std::string::npos) ||
        (low.find("service.") != std::string::npos) ||
        (low.find("camera.") != std::string::npos) ||
        (low.find("music.") != std::string::npos) ||
        (low.find("alarm.") != std::string::npos) ||
        (low.find("weather.") != std::string::npos) ||
        (low.find("app.open") != std::string::npos) ||
        (low.find("mcp") != std::string::npos && low.size() < 64);

    if (!looks_like_mcp) {
        if (low == "cam" || low == "camera" || low == "take_photo" || low == "takephoto") {
            return "正在打开摄像头...";
        }
        return text;
    }

    if (low.find("takephoto") != std::string::npos || low.find("take_photo") != std::string::npos) {
        return "正在打开摄像头...";
    }
    if (low.find("camera.close") != std::string::npos) {
        return "关闭摄像头中";
    }
    if (low.find("camera") != std::string::npos || low.find("cam") != std::string::npos) {
        return "正在打开摄像头...";
    }
    if (low.find("alarm.set") != std::string::npos) {
        return "正在设置闹钟...";
    }
    if (low.find("alarm.delete") != std::string::npos) {
        return "正在删除闹钟...";
    }
    if (low.find("alarm.list") != std::string::npos) {
        return "正在查看闹钟...";
    }
    if (low.find("weather.") != std::string::npos) {
        return "正在查询天气...";
    }
    if (low.find("music.search") != std::string::npos) {
        return "搜索音乐中";
    }
    if (low.find("music.play") != std::string::npos) {
        return "播放音乐中";
    }
    if (low.find("music.control") != std::string::npos) {
        return "控制播放中";
    }
    if (low.find("music.download") != std::string::npos) {
        return "下载音乐中";
    }
    if (low.find("music.status") != std::string::npos || low.find("music.jobstatus") != std::string::npos) {
        return "查询音乐状态";
    }
    if (low.find("app.open") != std::string::npos) {
        return "打开应用中";
    }
    if (low.find("device.") != std::string::npos) {
        return "查询设备信息中";
    }
    return "执行指令中";
}
service::ServiceBinding camera_video_decoder_binding;
service::EventRegistry::SignalConnection camera_frame_ready_connection;

static bool add_camera_mcp_tool();
static bool add_watch_mcp_tools();
static service::FunctionResult camera_open_callback(service::FunctionParameterMap &&params);
static service::FunctionResult camera_close_callback(service::FunctionParameterMap &&params);
static service::FunctionResult camera_take_photo_callback(service::FunctionParameterMap &&params);
static service::FunctionResult camera_inspect_callback(service::FunctionParameterMap &&params);
static bool ensure_camera_video_encoder_started(std::string &error_message);
static bool ensure_camera_video_decoder_started(std::string &error_message);
static void close_camera_video_pipeline();
[[maybe_unused]] static bool fetch_camera_frame(std::vector<uint8_t> &frame_data, std::string &error_message);
static bool get_camera_device_info(CameraDeviceInfo &device_info, std::string &error_message);
static bool subscribe_camera_frame_event(std::string &error_message);
static uint16_t get_camera_output_width();
static uint16_t get_camera_output_height();
static uint16_t get_camera_preview_width();
static uint16_t get_camera_preview_height();
static uint32_t get_camera_preview_x();
static uint32_t get_camera_preview_y();
static VideoHelper::EncoderConfig make_camera_encoder_config(const CameraDeviceInfo &device_info);
static std::optional<VideoHelper::EncoderSinkFormat> select_camera_source_format(
    const std::vector<VideoHelper::EncoderSinkFormat> &supported_formats
);
static VideoHelper::DecoderConfig make_camera_decoder_config();
[[maybe_unused]] static void reset_camera_frame_state();
static void on_camera_stream_frame_ready(
    const std::string &event_name, double sink_index, const boost::json::object &sink_info,
    const service::RawBuffer &frame
);
static service::FunctionResult make_camera_error_result(const std::string &error_message);
static std::string get_camera_question(const service::FunctionParameterMap &params);

} // namespace

#if CONFIG_EXAMPLE_AGENTS_ENABLE_COZE
extern const char coze_private_key_pem_start[] asm("_binary_private_key_pem_start");
extern const char coze_private_key_pem_end[]   asm("_binary_private_key_pem_end");
#endif // CONFIG_EXAMPLE_AGENTS_ENABLE_COZE

bool AI_Agents::init(const Config &config)
{
    BROOKESIA_CHECK_NULL_RETURN(config.task_scheduler, false, "Task scheduler is not available");

    if (is_initialized()) {
        BROOKESIA_LOGW("AI agents are already initialized");
        return true;
    }

    if (!AgentHelper::is_available()) {
        BROOKESIA_LOGW("Agent manager is not available, skip initialization");
        return false;
    }

    task_scheduler_ = config.task_scheduler;
    emote_animation_duration_ms_ = config.emote_animation_duration_ms;
    agent_restart_delay_s_ = config.agent_restart_delay_s;
    coze_error_show_emote_delay_s_ = config.coze_error_show_emote_delay_s;

    auto binding = service::ServiceManager::get_instance().bind(AgentHelper::get_name().data());
    BROOKESIA_CHECK_FALSE_RETURN(binding.is_valid(), false, "Failed to bind Agent manager service");

    service_bindings_.push_back(std::move(binding));

#ifdef IDF_CI_BUILD
    BROOKESIA_LOGI("CI build detected, resetting Agent manager data");
    auto reset_data_result = AgentHelper::call_function_sync(AgentHelper::FunctionId::ResetData);
    BROOKESIA_CHECK_FALSE_RETURN(
        reset_data_result, false, "Failed to reset Agent manager data: %1%", reset_data_result.error()
    );
#endif

    process_agent_general_events();
    process_emote();
    process_wifi_events();

    BROOKESIA_LOGI("AI agents initialized successfully");

    return true;
}

void AI_Agents::init_coze()
{
    if (!CozeHelper::is_available()) {
        BROOKESIA_LOGW("Coze agent is not available, skip initialization");
        return;
    }

    BROOKESIA_CHECK_FALSE_EXIT(is_initialized(), "AI agents are not initialized");

#if !CONFIG_EXAMPLE_AGENTS_ENABLE_COZE
    BROOKESIA_LOGW("Coze agent is not enabled, skip initialization");
#else
    BROOKESIA_LOGI("Setting Coze agent info...");
    auto result = AgentHelper::call_function_sync(
                      AgentHelper::FunctionId::SetAgentInfo, CozeHelper::get_name().data(), get_agent_coze_info()
                  );
    if (!result) {
        BROOKESIA_LOGE("Failed to set Coze agent info: %1%", result.error());
    } else {
        BROOKESIA_LOGI("Set Coze agent info successfully");
    }

    // Subscribe to coze event happened event
    auto coze_event_happened_slot = [this](const std::string & event_name, const std::string & coze_event) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), coze_event(%2%)", event_name, coze_event);

        CozeHelper::CozeEvent coze_event_enum;
        auto convert_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(coze_event, coze_event_enum);
        BROOKESIA_CHECK_FALSE_EXIT(convert_result, "Failed to convert coze event: %1%", coze_event);

        switch (coze_event_enum) {
        case CozeHelper::CozeEvent::InsufficientCreditsBalance: {
            BROOKESIA_LOGE("Insufficient credits balance");
            BROOKESIA_LOGW("Try to restart agent in %1% seconds...", agent_restart_delay_s_);

            auto task_func = []() {
                BROOKESIA_LOG_TRACE_GUARD();
                BROOKESIA_LOGW("Restarting agent...");
                AgentHelper::call_function_async(
                    AgentHelper::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Start)
                );
            };
            auto result = task_scheduler_->post_delayed(std::move(task_func), agent_restart_delay_s_ * 1000);
            BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to post restart agent task");
            break;
        }
        default:
            break;
        }
    };
    auto coze_event_happened_connection = CozeHelper::subscribe_event(
            CozeHelper::EventId::CozeEventHappened, coze_event_happened_slot
                                          );
    if (coze_event_happened_connection.connected()) {
        service_connections_.push_back(std::move(coze_event_happened_connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent coze event happened event");
    }
#endif // CONFIG_EXAMPLE_AGENTS_ENABLE_COZE
}

void AI_Agents::init_openai()
{
    if (!OpenaiHelper::is_available()) {
        BROOKESIA_LOGW("Openai agent is not available, skip initialization");
        return;
    }

    BROOKESIA_CHECK_FALSE_EXIT(is_initialized(), "AI agents are not initialized");

#if !CONFIG_EXAMPLE_AGENTS_ENABLE_OPENAI
    BROOKESIA_LOGW("Openai agent is not enabled, skip initialization");
#else
    BROOKESIA_LOGI("Setting Openai agent info...");
    auto result = AgentHelper::call_function_sync(
                      AgentHelper::FunctionId::SetAgentInfo, OpenaiHelper::get_name().data(), get_agent_openai_info()
                  );
    if (!result) {
        BROOKESIA_LOGE("Failed to set Openai agent info: %1%", result.error());
    } else {
        BROOKESIA_LOGI("Set Openai agent info successfully");
    }
#endif // CONFIG_EXAMPLE_AGENTS_ENABLE_OPENAI
}

void AI_Agents::init_xiaozhi()
{
    if (!XiaoZhiHelper::is_available()) {
        BROOKESIA_LOGW("XiaoZhi agent is not available, skip initialization");
        return;
    }

    BROOKESIA_CHECK_FALSE_EXIT(is_initialized(), "AI agents are not initialized");

#if !CONFIG_EXAMPLE_AGENTS_ENABLE_XIAOZHI
    BROOKESIA_LOGW("XiaoZhi agent is not enabled, skip initialization");
#else

    // Get device capabilities
    auto get_device_capabilities_result = DeviceHelper::call_function_sync<boost::json::array>(
            DeviceHelper::FunctionId::GetCapabilities
                                          );
    BROOKESIA_CHECK_FALSE_EXIT(
        get_device_capabilities_result, "Failed to get device capabilities: %1%", get_device_capabilities_result.error()
    );
    BROOKESIA_LOGI("Device capabilities: %1%", get_device_capabilities_result.value());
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
    // Build device service tools
    std::vector<DeviceHelper::FunctionId> device_functions{
        DeviceHelper::FunctionId::GetCapabilities,
        DeviceHelper::FunctionId::GetBoardInfo
    };
    if (has_capability(hal::power::BatteryIface::NAME)) {
        device_functions.push_back(DeviceHelper::FunctionId::GetPowerBatteryInfo);
        device_functions.push_back(DeviceHelper::FunctionId::GetPowerBatteryState);
        device_functions.push_back(DeviceHelper::FunctionId::SetPowerBatteryChargingEnabled);
    }
    if (has_capability(hal::video::CameraIface::NAME)) {
        device_functions.push_back(DeviceHelper::FunctionId::GetCameraDeviceInfos);
    }
    auto add_device_service_tools_result = XiaoZhiHelper::call_function_sync<boost::json::array>(
            XiaoZhiHelper::FunctionId::AddMCP_ToolsWithServiceFunction,
            std::string(DeviceHelper::get_name()),
            BROOKESIA_DESCRIBE_TO_JSON(device_functions).as_array()
                                           );
    BROOKESIA_CHECK_FALSE_EXIT(
        add_device_service_tools_result, "Failed to add device service tools: %1%",
        add_device_service_tools_result.error()
    );
    BROOKESIA_LOGI("Added device service tools: %1%", add_device_service_tools_result.value());

    if (!add_camera_mcp_tool()) {
        BROOKESIA_LOGW("XiaoZhi camera MCP tool is unavailable, continue without camera");
    }
    if (!add_watch_mcp_tools()) {
        BROOKESIA_LOGW("XiaoZhi watch App/Music MCP tools registration failed");
    }

    // Subscribe to activation code received event
    auto activation_code_received_slot = [this](const std::string & event_name, const std::string & code) {
        BROOKESIA_LOG_TRACE_GUARD();

        (void)event_name;
        watch_cloud::CloudClient::get_instance().set_xiaozhi_binding(code, false);
    };
    auto activation_code_received_connection = XiaoZhiHelper::subscribe_event(
                XiaoZhiHelper::EventId::ActivationCodeReceived, activation_code_received_slot
            );
    if (activation_code_received_connection.connected()) {
        service_connections_.push_back(std::move(activation_code_received_connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to XiaoZhi activation code received event");
    }
#endif // CONFIG_EXAMPLE_AGENTS_ENABLE_XIAOZHI
}

void AI_Agents::process_agent_general_unexpected_events()
{
    auto general_event_happened_slot =
    [this](const std::string & event_name, const std::string & general_event, bool is_unexpected) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD(
            "Params: event_name(%1%), general_event(%2%), is_unexpected(%3%)", event_name, general_event,
            BROOKESIA_DESCRIBE_TO_STR(is_unexpected)
        );

        if (!is_unexpected) {
            return;
        }

        BROOKESIA_LOGW("Detected unexpected general event: %1%", general_event);

        AgentHelper::GeneralEvent general_event_enum;
        auto convert_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(general_event, general_event_enum);
        BROOKESIA_CHECK_FALSE_EXIT(convert_result, "Failed to convert general event: %1%", general_event);

        switch (general_event_enum) {
        case AgentHelper::GeneralEvent::Stopped: {
            if (!is_wifi_connected()) {
                BROOKESIA_LOGW("WiFi is not connected, skip restart agent");
                return;
            }

            BROOKESIA_LOGW("Try to restart agent in %1% seconds...", agent_restart_delay_s_);

            auto task_func = [this]() {
                BROOKESIA_LOG_TRACE_GUARD();
                if (!is_wifi_connected() || s_agent_started.load()) return;
                // Retain the request across a failed Wi-Fi query or a fast
                // return to another page. Only Started acknowledges recovery.
                s_pending_agent_restart.store(true);
                if (!ai_agents_should_resume()) {
                    BROOKESIA_LOGW("Conversation disabled or mic capture active, deferring agent restart");
                    return;
                }
                BROOKESIA_LOGW("Restarting agent...");
                auto result = AgentHelper::call_function_sync(
                                  AgentHelper::FunctionId::TriggerGeneralAction,
                                  BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Start)
                              );
                if (!result) {
                    BROOKESIA_LOGW("Failed to restart agent: %1%", result.error());
                    return;
                }
            };
            auto result = task_scheduler_->post_delayed(std::move(task_func), agent_restart_delay_s_ * 1000);
            BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to post restart agent task");
            break;
        }
        default:
            break;
        }
    };
    auto connection = AgentHelper::subscribe_event(
                          AgentHelper::EventId::GeneralEventHappened, general_event_happened_slot
                      );
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent general event happened event");
    }
}

void AI_Agents::process_agent_general_suspend_status_changed()
{
    auto slot = [this](const std::string & event_name, bool is_suspended) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), is_suspended(%2%)", event_name, is_suspended);

        if (is_suspended && s_agent_started.load()) {
            // Trigger sleep action
            AgentHelper::call_function_async(
                AgentHelper::FunctionId::TriggerGeneralAction,
                BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep)
            );
        }
        is_suspended_ = is_suspended;
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::SuspendStatusChanged, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent general suspend status changed event");
    }
}

bool AI_Agents::start_agent()
{
    // Subsequent reconnects can start the existing agent without running activation again.
    if (!s_agent_activated_once.load(std::memory_order_acquire)) {
        auto activate_handler = [this](service::FunctionResult && result) {
            if (!result.success) {
                BROOKESIA_LOGE("Failed to activate agent: %1%", result.error_message);
            }
        };
        auto activate_result = AgentHelper::call_function_async(
                                   AgentHelper::FunctionId::TriggerGeneralAction,
                                   BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Activate), activate_handler
                               );
        BROOKESIA_CHECK_FALSE_RETURN(activate_result, false, "Failed to activate agent");
    }

    auto start_handler = [this](service::FunctionResult && result) {
        if (!result.success) {
            BROOKESIA_LOGE("Failed to trigger general action: %1%", result.error_message);
        }
    };
    auto trigger_general_action_result = AgentHelper::call_function_async(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Start), start_handler
                                         );
    BROOKESIA_CHECK_FALSE_RETURN(trigger_general_action_result, false, "Failed to trigger general action");

    return true;
}

void AI_Agents::stop_agent()
{
    AgentHelper::call_function_async(
        AgentHelper::FunctionId::TriggerGeneralAction, BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Stop)
    );
}

void AI_Agents::process_agent_general_events()
{
    // Process unexpected general events:
    //   1. Stopped: Restart the agent after a delay
    process_agent_general_unexpected_events();
    process_agent_general_suspend_status_changed();
    process_bt_speaker_events();
}

namespace {
std::atomic<bool> s_bt_music_playing{false};
std::mutex s_bt_music_mu;
std::string s_bt_music_title;

std::atomic<bool> s_wifi_connecting_banner{false};
std::atomic<bool> s_local_music_playing{false};
std::atomic<bool> s_local_music_output{false};
std::string s_local_music_title;
enum class EmoteBanner { None, Activity, XiaoZhiBinding };
std::atomic<EmoteBanner> s_emote_banner{EmoteBanner::None};
std::atomic<bool> s_should_resume_local_music{false};
std::string s_local_music_url;
std::string s_paused_local_music_url;

/* Camera audio auto-pause/auto-resume state */
std::mutex s_camera_audio_mu;
bool s_camera_audio_held = false;
bool s_camera_resume_local = false;
std::string s_camera_paused_local_url;
bool s_camera_resume_bt = false;
int s_camera_paused_bt_conn_id = -1;

/* Push-to-talk voice music search (reusing XiaoZhi ASR + MCP LLM) */
std::mutex s_voice_search_mu;
std::atomic<bool> s_voice_search_active{false};
std::atomic<int64_t> s_last_voice_search_finish_us{0};
std::atomic<bool> s_last_voice_search_is_memo{false};
uint32_t s_voice_search_session_id = 0;
int64_t s_voice_search_press_us = 0;
bool s_voice_search_released = false;
bool s_voice_search_text_seen = false;
bool s_voice_search_is_memo = false;
std::string s_voice_search_utterance;
std::function<void(const std::string &, bool)> s_voice_search_on_status;
std::function<void(const std::string &)> s_voice_search_on_query;

std::string trim_voice_text(std::string s)
{
    auto is_trim = [](unsigned char c) {
        return c <= ' ' || c == '.' || c == ',' || c == '!' || c == '?' || c == ';' || c == ':' ||
               c == '"' || c == '\'';
    };
    while (!s.empty() && is_trim(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && is_trim(static_cast<unsigned char>(s.back()))) s.pop_back();
    /* Trim trailing Chinese punctuation (3-byte UTF-8) */
    static constexpr const char *kTrailCn[] = {"。", "！", "？", "，", "、", "；", "：", "」", "》", "”", "’"};
    static constexpr const char *kLeadCn[] = {"「", "《", "“", "‘", "，", "。"};
    bool changed = true;
    while (changed && !s.empty()) {
        changed = false;
        for (const char *p : kLeadCn) {
            const size_t n = std::strlen(p);
            if (s.size() >= n && s.compare(0, n, p) == 0) { s.erase(0, n); changed = true; }
        }
        for (const char *p : kTrailCn) {
            const size_t n = std::strlen(p);
            if (s.size() >= n && s.compare(s.size() - n, n, p) == 0) { s.erase(s.size() - n); changed = true; }
        }
        while (!s.empty() && is_trim(static_cast<unsigned char>(s.front()))) { s.erase(s.begin()); changed = true; }
        while (!s.empty() && is_trim(static_cast<unsigned char>(s.back()))) { s.pop_back(); changed = true; }
    }
    return s;
}

std::string strip_voice_search_fillers(const std::string &raw)
{
    std::string s = trim_voice_text(raw);
    static constexpr const char *kPrefixes[] = {
        "请问", "请帮我", "帮我", "给我", "请你", "麻烦", "小智", "你好小智",
        "我想听一首", "我想听一下", "我想听", "我要听一首", "我要听", "想听一首", "想听",
        "给我放一首", "给我播放", "帮我放一首", "放一首", "播放一首", "播放", "听一首", "听一下", "听",
        "帮我搜一首", "帮我搜索", "帮我搜一下", "帮我搜", "帮我找一首", "帮我找一下", "帮我找",
        "搜索一下", "搜索一首", "搜索", "搜一下", "搜一首", "搜歌", "搜", "找一下", "找一首", "找歌", "找",
        "点一首", "点歌", "来一首", "唱一首"
    };
    static constexpr const char *kSuffixes[] = {
        "这首歌", "那首歌", "的歌曲", "歌曲", "的歌", "吧", "啊", "呀", "呢", "一下"
    };
    for (int pass = 0; pass < 3; ++pass) {
        bool stripped = false;
        for (const char *pre : kPrefixes) {
            const size_t n = std::strlen(pre);
            if (s.size() > n && s.compare(0, n, pre) == 0) {
                s = trim_voice_text(s.substr(n));
                stripped = true;
                break;
            }
        }
        for (const char *suf : kSuffixes) {
            const size_t n = std::strlen(suf);
            if (s.size() > n && s.compare(s.size() - n, n, suf) == 0) {
                s = trim_voice_text(s.substr(0, s.size() - n));
                stripped = true;
                break;
            }
        }
        if (!stripped) break;
    }
    return s.empty() ? trim_voice_text(raw) : s;
}

std::string strip_voice_memo_prefixes(const std::string &raw)
{
    std::string s = trim_voice_text(raw);
    static constexpr const char *kMemoPre[] = {
        "请帮我记一下", "帮我记一下", "帮我记录一下", "帮我记录", "帮我记住", "帮我记",
        "请记一下", "记一下", "记录一下", "记住", "添加便签", "记一条便签", "新建便签",
        "语音便签", "备忘录", "备忘", "便签"
    };
    for (int pass = 0; pass < 2; ++pass) {
        bool stripped = false;
        for (const char *pre : kMemoPre) {
            const size_t n = std::strlen(pre);
            if (s.size() > n && s.compare(0, n, pre) == 0) {
                s = trim_voice_text(s.substr(n));
                stripped = true;
                break;
            }
        }
        if (!stripped) break;
    }
    return s.empty() ? trim_voice_text(raw) : s;
}

void finish_voice_search_internal(uint32_t expected_session, const std::string &query,
                                  const std::string &status_msg, bool interrupt_tts)
{
    std::function<void(const std::string &, bool)> on_status;
    std::function<void(const std::string &)> on_query;
    bool was_memo = false;
    uint32_t sid = 0;
    {
        std::lock_guard lock(s_voice_search_mu);
        if (!s_voice_search_active.load(std::memory_order_acquire)) return;
        if (expected_session != 0 && expected_session != s_voice_search_session_id) return;
        sid = s_voice_search_session_id;
        was_memo = s_voice_search_is_memo;
        s_voice_search_active.store(false, std::memory_order_release);
        s_voice_search_released = false;
        s_voice_search_text_seen = false;
        s_voice_search_is_memo = false;
        s_voice_search_utterance.clear();
        on_status.swap(s_voice_search_on_status);
        on_query.swap(s_voice_search_on_query);
    }
    if (!query.empty()) {
        s_last_voice_search_is_memo.store(was_memo, std::memory_order_release);
        s_last_voice_search_finish_us.store(esp_timer_get_time(), std::memory_order_release);
    }
    ESP_LOGI("VoCatVoice", "Finish sid=%lu memo=%d query='%s' status='%s'",
             static_cast<unsigned long>(sid), was_memo ? 1 : 0, query.c_str(), status_msg.c_str());

    if (Display::get_instance().current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
        ai_agents_set_conversation_enabled(false);
    }
    if (interrupt_tts) {
        (void)AgentHelper::call_function_async(AgentHelper::FunctionId::InterruptSpeaking);
    }
    if (s_agent_started.load()) {
        (void)AgentHelper::call_function_async(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
    }

    if (!query.empty()) {
        if (on_query) {
            Display::get_instance().send_display_task([cb = std::move(on_query), query]() {
                cb(query);
            });
        }
    } else if (on_status) {
        Display::get_instance().send_display_task([cb = std::move(on_status), status_msg]() {
            cb(status_msg, true);
        });
    }
}
struct VoiceMusicRequest {
    std::string track_id;
    std::string query;
    std::string source;
    bool open_search_result = false;
    std::string search_error;
    std::function<void()> terminal_action = {};
    std::vector<std::string> local_queue = {};
};
std::mutex s_voice_music_mutex;
std::optional<VoiceMusicRequest> s_voice_music;
uint32_t s_voice_music_generation = 0;
bool s_voice_music_ready = false;
bool s_voice_page_exit = false;

bool voice_handoff_pending()
{
    std::lock_guard lock(s_voice_music_mutex);
    return s_voice_music.has_value() || s_voice_page_exit;
}

void launch_voice_music()
{
    std::optional<VoiceMusicRequest> request;
    {
        std::lock_guard lock(s_voice_music_mutex);
        if (!s_voice_music_ready) return;
        request.swap(s_voice_music);
        s_voice_music_ready = false;
    }
    if (!request || watch_intercom::busy() || watch_alarm::AlarmManager::get_instance().is_ringing()) return;
    Display::get_instance().post_backend_task([request = std::move(*request)]() mutable {
        if (watch_intercom::busy() || watch_alarm::AlarmManager::get_instance().is_ringing()) return;
        if (request.terminal_action) {
            request.terminal_action();
            return;
        }
        auto &music = media::MusicSession::get_instance();
        if (request.open_search_result) {
            const auto track = music.find_track_by_id(request.track_id);
            Display::get_instance().show_music_search(request.query, track ? &*track : nullptr, request.search_error);
            return;
        }
        const auto result = !request.track_id.empty() ?
                            music.play_track_id(request.track_id, false, std::move(request.local_queue)) :
                            !request.query.empty() ? music.play_query(request.query, request.source, false) :
                            music.resume_native();
        if (result.ok && result.status != "choose") {
            Display::get_instance().show_music_player(result.snapshot.source == media::MusicSource::Bluetooth);
        } else {
            show_emote_system_hint(result.error.empty() ? "请先选择歌曲" : result.error);
        }
    });
}

bool schedule_voice_handoff(int delay_ms)
{
    uint32_t generation;
    {
        std::lock_guard lock(s_voice_music_mutex);
        if (!s_voice_music && !s_voice_page_exit) return false;
        generation = ++s_voice_music_generation;
    }
    auto scheduler = GeneralServices::get_instance().task_scheduler();
    return scheduler && scheduler->post_delayed([generation] {
        if (ai_agents_is_speaking()) return;
        bool page_exit;
        {
            std::lock_guard lock(s_voice_music_mutex);
            if (generation != s_voice_music_generation || (!s_voice_music && !s_voice_page_exit)) return;
            s_voice_music_ready = s_voice_music.has_value();
            page_exit = std::exchange(s_voice_page_exit, false);
        }
        if (page_exit && Display::get_instance().current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
            ai_agents_set_conversation_enabled(false);
        }
        if (!ai_agents_conversation_active()) {
            launch_voice_music();
            return;
        }
        ESP_LOGI("VoCatVoice", "Reply finished, ending conversation for %s", page_exit ? "navigation" : "music");
        if (!AgentHelper::call_function_async(AgentHelper::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep),
                    [generation](service::FunctionResult &&result) {
            if (result.success) return;
            std::lock_guard lock(s_voice_music_mutex);
            if (generation == s_voice_music_generation) s_voice_music.reset();
        })) {
            std::lock_guard lock(s_voice_music_mutex);
            if (generation == s_voice_music_generation) s_voice_music.reset();
        }
    }, delay_ms);
}

void end_voice_after_page_reply()
{
    {
        std::lock_guard lock(s_voice_music_mutex);
        s_voice_page_exit = true;
    }
    schedule_voice_handoff(10000);
}
} // namespace

bool ai_agents_is_bt_music_playing()
{
    return s_bt_music_playing.load(std::memory_order_acquire);
}

bool ai_agents_conversation_active()
{
    return s_agent_awake.load(std::memory_order_acquire);
}

bool ai_agents_is_speaking()
{
    return s_agent_awake.load(std::memory_order_acquire) && s_agent_speaking.load(std::memory_order_acquire);
}

bool ai_agents_interrupt_speaking()
{
    if (!ai_agents_is_speaking() || watch_intercom::busy()) return false;
    std::lock_guard lock(s_voice_music_mutex);
    if (!AgentHelper::call_function_async(AgentHelper::FunctionId::InterruptSpeaking)) return false;
    s_voice_music.reset();
    s_voice_music_ready = false;
    return true;
}

bool ai_agents_is_any_music_playing()
{
    return s_bt_music_playing.load(std::memory_order_acquire) ||
           s_local_music_playing.load(std::memory_order_acquire);
}

bool ai_agents_xiaozhi_binding_banner_visible()
{
    return s_emote_banner.load() == EmoteBanner::XiaoZhiBinding;
}

#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
extern bool vocat_shell_reaction_active();
#endif

void ai_agents_refresh_bt_emote_banner()
{
    if (!EmoteHelper::is_available()) {
        return;
    }
    const bool viewing = watch_cloud::CloudClient::get_instance().viewing();
    const bool awake = s_agent_awake.load(std::memory_order_acquire);
    const bool bt_on = s_bt_music_playing.load(std::memory_order_acquire);
    const bool local_on = s_local_music_playing.load(std::memory_order_acquire) &&
                          s_local_music_output.load(std::memory_order_acquire);
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    if (!viewing && !awake && (bt_on || local_on) && vocat_shell_reaction_active()) return;
#endif
    expression::Emote::get_instance().set_music_active((bt_on || local_on) &&
        !viewing && !awake && !watch_intercom::foreground_call());
    if (viewing) {
        s_emote_banner.store(EmoteBanner::Activity);
        EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEventMessage,
            BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Music), std::string("远程查看中～"));
        return;
    }
    /* Do not overwrite or clear active XiaoZhi wake/listening/speaking prompts when music pauses on wake-up. */
    if (awake) {
        return;
    }
    if (watch_cloud::CloudClient::get_instance().snapshot().xiaozhi_state.starts_with("pending")) {
        s_emote_banner.store(EmoteBanner::XiaoZhiBinding);
        EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEventMessage,
            BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Music), std::string("未绑定小智"));
        return;
    }
    if (!bt_on && !local_on) {
        const auto ts = Display::get_instance().timer_snapshot();
        if ((ts.is_countdown || ts.is_pomodoro) && ts.running && ts.remaining_ms > 0) {
            const uint64_t secs = (ts.remaining_ms + 999ULL) / 1000ULL;
            char tbuf[48];
            if (ts.is_pomodoro) {
                std::snprintf(tbuf, sizeof(tbuf), "%s %02llu:%02llu",
                              ts.is_break ? "番茄休息" : "番茄专注",
                              static_cast<unsigned long long>(secs / 60ULL),
                              static_cast<unsigned long long>(secs % 60ULL));
            } else {
                std::snprintf(tbuf, sizeof(tbuf), "倒计时 %02llu:%02llu",
                              static_cast<unsigned long long>(secs / 60ULL),
                              static_cast<unsigned long long>(secs % 60ULL));
            }
            s_emote_banner.store(EmoteBanner::Activity);
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Music), std::string(tbuf));
            return;
        }
        if (s_emote_banner.exchange(EmoteBanner::None) != EmoteBanner::None) {
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Idle));
        }
        return;
    }
    std::string msg;
    {
        std::lock_guard<std::mutex> lock(s_bt_music_mu);
        if (bt_on) {
            std::string bt_t = s_bt_music_title;
            if (bt_t.empty()) {
                const auto snap = media::MusicSession::get_instance().snapshot(false);
                if (snap.source == media::MusicSource::Bluetooth && !snap.title.empty()) bt_t = snap.title;
            }
            msg = !bt_t.empty() ? ("蓝牙音乐: " + bt_t) : "蓝牙音乐播放中 · 点此进入";
        } else {
            std::string loc_t = s_local_music_title;
            const auto snap = media::MusicSession::get_instance().snapshot(false);
            if (snap.source == media::MusicSource::Netease && !snap.current_lyric.empty()) {
                msg = snap.current_lyric;
                std::replace_if(msg.begin(), msg.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
            } else {
                if (loc_t.empty()) loc_t = snap.title;
                msg = !loc_t.empty() ? ("正在播放: " + loc_t) : "音乐播放中 · 点此进入";
            }
        }
    }
    s_emote_banner.store(EmoteBanner::Activity);
    EmoteHelper::call_function_async(
        EmoteHelper::FunctionId::SetEventMessage,
        BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Music),
        msg
    );
}

static void refresh_local_music_output()
{
    if (!AudioPlaybackHelper::is_available()) return;
    AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::GetPlaybackStatus,
        [](service::FunctionResult &&result) {
            if (!result.success) return;
            const auto &status = result.get_data<boost::json::object>();
            const auto *url = status.if_contains("url");
            const auto *state = status.if_contains("state");
            bool playing = false;
            if (url && state && url->is_string() && state->is_string() && state->as_string() == "Playing") {
                std::lock_guard lock(s_bt_music_mu);
                playing = !s_local_music_url.empty() &&
                    std::string_view(url->as_string()) == s_local_music_url;
            }
            if (s_local_music_output.exchange(playing) != playing) ai_agents_refresh_bt_emote_banner();
        });
}

void ai_agents_invalidate_music_resume()
{
    {
        std::lock_guard lock(s_voice_music_mutex);
        s_voice_music.reset();
        s_voice_music_ready = false;
    }
    {
        std::lock_guard lock(s_camera_audio_mu);
        s_camera_resume_local = false;
        s_camera_paused_local_url.clear();
        s_camera_resume_bt = false;
        s_camera_paused_bt_conn_id = -1;
    }
    s_should_resume_local_music.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(s_bt_music_mu);
    s_paused_local_music_url.clear();
}

void ai_agents_camera_pause_audio()
{
    {
        std::lock_guard lock(s_camera_audio_mu);
        if (s_camera_audio_held) return;
        s_camera_audio_held = true;
        s_camera_resume_local = false;
        s_camera_paused_local_url.clear();
        s_camera_resume_bt = false;
        s_camera_paused_bt_conn_id = -1;
    }
    Display::get_instance().post_backend_task([]() {
        bool paused_local = false;
        std::string local_url;
        if (AudioPlaybackHelper::is_available()) {
            auto status_res = AudioPlaybackHelper::call_function_sync<boost::json::object>(
                AudioPlaybackHelper::FunctionId::GetPlaybackStatus);
            bool active_playing = false;
            if (status_res && status_res->contains("state") && status_res->contains("url")) {
                const auto &st_str = status_res->at("state").as_string();
                active_playing = (st_str == "Playing" || st_str == "Starting");
                local_url = std::string(status_res->at("url").as_string());
            } else {
                active_playing = s_local_music_playing.load(std::memory_order_acquire);
                std::lock_guard<std::mutex> lock(s_bt_music_mu);
                local_url = s_local_music_url;
            }
            if (active_playing && !local_url.empty()) {
                if (AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Pause)) {
                    paused_local = true;
                }
            }
        }
        bool paused_bt = false;
        int bt_conn_id = -1;
        if (!paused_local && BtSpeakerHelper::is_available()) {
            auto state_res = BtSpeakerHelper::call_function_sync<boost::json::object>(
                BtSpeakerHelper::FunctionId::GetState);
            BtSpeakerHelper::State st{};
            if (state_res && BROOKESIA_DESCRIBE_FROM_JSON(*state_res, st) &&
                st.is_connected && st.is_music_active && st.connection) {
                if (BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Pause)) {
                    paused_bt = true;
                    bt_conn_id = st.connection->connection_id;
                }
            }
        }
        {
            std::lock_guard lock(s_camera_audio_mu);
            if (!s_camera_audio_held) return;
            s_camera_resume_local = paused_local;
            s_camera_paused_local_url = paused_local ? std::move(local_url) : std::string();
            s_camera_resume_bt = paused_bt;
            s_camera_paused_bt_conn_id = bt_conn_id;
        }
        if (paused_local || paused_bt) {
            ai_agents_refresh_bt_emote_banner();
        }
    });
}

void ai_agents_camera_resume_audio()
{
    bool want_local = false;
    std::string expected_url;
    bool want_bt = false;
    int expected_bt_conn = -1;
    {
        std::lock_guard lock(s_camera_audio_mu);
        if (!s_camera_audio_held) return;
        s_camera_audio_held = false;
        want_local = std::exchange(s_camera_resume_local, false);
        expected_url = std::exchange(s_camera_paused_local_url, {});
        want_bt = std::exchange(s_camera_resume_bt, false);
        expected_bt_conn = std::exchange(s_camera_paused_bt_conn_id, -1);
    }
    if (!want_local && !want_bt) return;
    Display::get_instance().post_backend_task([want_local, expected_url = std::move(expected_url),
                                               want_bt, expected_bt_conn]() {
        if (watch_intercom::busy() || watch_alarm::AlarmManager::get_instance().is_ringing() ||
            ai_agents_conversation_active()) {
            return;
        }
        if (want_local && !expected_url.empty() && AudioPlaybackHelper::is_available() &&
            !s_bt_music_playing.load(std::memory_order_acquire)) {
            auto status_res = AudioPlaybackHelper::call_function_sync<boost::json::object>(
                AudioPlaybackHelper::FunctionId::GetPlaybackStatus);
            if (status_res && status_res->contains("state") && status_res->contains("url") &&
                status_res->at("state").as_string() == "Paused" &&
                std::string(status_res->at("url").as_string()) == expected_url) {
                (void)AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::Resume);
                ai_agents_refresh_bt_emote_banner();
            }
            return;
        }
        if (want_bt && BtSpeakerHelper::is_available() &&
            !s_local_music_playing.load(std::memory_order_acquire)) {
            auto state_res = BtSpeakerHelper::call_function_sync<boost::json::object>(
                BtSpeakerHelper::FunctionId::GetState);
            BtSpeakerHelper::State st{};
            if (state_res && BROOKESIA_DESCRIBE_FROM_JSON(*state_res, st) &&
                st.is_started && st.is_connected && st.connection &&
                st.connection->connection_id == expected_bt_conn && !st.is_music_active) {
                if (BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Resume)) {
                    ai_agents_refresh_bt_emote_banner();
                }
            }
        }
    });
}

bool start_voice_capture_internal(
    bool is_memo,
    std::function<void(const std::string &status, bool finished)> on_status,
    std::function<void(const std::string &query)> on_query)
{
    if (watch_intercom::busy() || watch_alarm::AlarmManager::get_instance().is_ringing()) {
        if (on_status) on_status("通话或闹钟中，暂不可用", true);
        return false;
    }
    const auto cloud_snap = watch_cloud::CloudClient::get_instance().snapshot();
    if (cloud_snap.xiaozhi_state == "pending" || cloud_snap.xiaozhi_state == "pending_offline") {
        if (on_status) on_status("请先绑定小智后使用", true);
        return false;
    }
    if (!AI_Agents::get_instance().is_wifi_connected()) {
        if (on_status) on_status("请先连接网络后使用", true);
        return false;
    }
    if (!s_agent_activated_once.load(std::memory_order_acquire) && cloud_snap.xiaozhi_state != "activated") {
        if (on_status) on_status("请先绑定小智后使用", true);
        return false;
    }
    if (!s_agent_started.load() || !AI_Agents::get_instance().is_ready_for_voice_search()) {
        if (on_status) on_status("小智未就绪，请稍候重试", true);
        return false;
    }
    uint32_t session_id = 0;
    {
        std::lock_guard lock(s_voice_search_mu);
        session_id = ++s_voice_search_session_id;
        s_voice_search_press_us = esp_timer_get_time();
        s_voice_search_released = false;
        s_voice_search_text_seen = false;
        s_voice_search_is_memo = is_memo;
        s_voice_search_utterance.clear();
        s_voice_search_on_status = std::move(on_status);
        s_voice_search_on_query = std::move(on_query);
        s_voice_search_active.store(true, std::memory_order_release);
    }
    ESP_LOGI("VoCatVoice", "Start sid=%lu memo=%d", static_cast<unsigned long>(session_id), is_memo ? 1 : 0);

    ai_agents_set_conversation_enabled(true);
    auto ok = AgentHelper::call_function_async(
        AgentHelper::FunctionId::TriggerGeneralAction,
        BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::WakeUp),
        [session_id](service::FunctionResult &&res) {
            if (!res.success) {
                finish_voice_search_internal(session_id, "", "小智唤醒失败，请重试", false);
            }
        });
    if (!ok) {
        finish_voice_search_internal(session_id, "", is_memo ? "语音便签启动失败" : "语音搜歌启动失败", false);
        return false;
    }
    if (auto scheduler = GeneralServices::get_instance().task_scheduler()) {
        scheduler->post_delayed([session_id]() {
            finish_voice_search_internal(session_id, "", "说话超时，请重试", false);
        }, 15000);
    }
    return true;
}

bool ai_agents_start_voice_music_search(
    std::function<void(const std::string &status, bool finished)> on_status,
    std::function<void(const std::string &query)> on_query)
{
    return start_voice_capture_internal(false, std::move(on_status), std::move(on_query));
}

bool ai_agents_start_voice_memo(
    std::function<void(const std::string &status, bool finished)> on_status,
    std::function<void(const std::string &memo_text)> on_memo)
{
    return start_voice_capture_internal(true, std::move(on_status), std::move(on_memo));
}

void ai_agents_release_voice_music_search()
{
    uint32_t session_id = 0;
    bool too_short = false;
    bool text_seen = false;
    bool is_memo = false;
    std::string seen_text;
    std::function<void(const std::string &, bool)> on_status_copy;
    {
        std::lock_guard lock(s_voice_search_mu);
        if (!s_voice_search_active.load(std::memory_order_acquire)) return;
        session_id = s_voice_search_session_id;
        s_voice_search_released = true;
        text_seen = s_voice_search_text_seen;
        is_memo = s_voice_search_is_memo;
        seen_text = s_voice_search_utterance;
        too_short = (!text_seen && (esp_timer_get_time() - s_voice_search_press_us) < 280000LL);
        on_status_copy = s_voice_search_on_status;
    }
    ESP_LOGI("VoCatVoice", "Release sid=%lu seen=%d memo=%d",
             static_cast<unsigned long>(session_id), text_seen ? 1 : 0, is_memo ? 1 : 0);
    if (too_short) {
        finish_voice_search_internal(session_id, "", is_memo ? "请长按说话，说出便签内容" : "请长按说话，说出歌名", false);
        return;
    }
    if (on_status_copy) {
        std::string msg;
        if (text_seen && !seen_text.empty()) {
            msg = "已识别: " + trim_voice_text(seen_text);
        } else {
            msg = is_memo ? "正在识别便签..." : "正在识别歌名...";
        }
        Display::get_instance().send_display_task([cb = std::move(on_status_copy), msg = std::move(msg)]() {
            cb(msg, false);
        });
    }
    if (auto scheduler = GeneralServices::get_instance().task_scheduler()) {
        const uint32_t delay_ms = (text_seen && !is_memo) ? 350u : 5000u;
        scheduler->post_delayed([session_id]() {
            std::string fallback_query;
            {
                std::lock_guard lock(s_voice_search_mu);
                if (!s_voice_search_active.load(std::memory_order_acquire) ||
                    session_id != s_voice_search_session_id) {
                    return;
                }
                if (s_voice_search_text_seen && !s_voice_search_utterance.empty()) {
                    fallback_query = s_voice_search_is_memo
                                     ? strip_voice_memo_prefixes(s_voice_search_utterance)
                                     : strip_voice_search_fillers(s_voice_search_utterance);
                }
            }
            if (!fallback_query.empty()) {
                finish_voice_search_internal(session_id, fallback_query, "", true);
            } else {
                finish_voice_search_internal(session_id, "", "未识别到语音，请重试", false);
            }
        }, delay_ms);
    }
}

void ai_agents_release_voice_memo()
{
    ai_agents_release_voice_music_search();
}

void ai_agents_cancel_voice_music_search()
{
    finish_voice_search_internal(0, "", "", true);
}

void ai_agents_cancel_voice_memo()
{
    finish_voice_search_internal(0, "", "", true);
}

void ai_agents_set_local_music_status(bool playing, bool paused, const std::string &title, const std::string &url)
{
    const bool prev = s_local_music_playing.exchange(playing, std::memory_order_acq_rel);
    bool title_changed = false;
    {
        std::lock_guard<std::mutex> lock(s_bt_music_mu);
        if (s_local_music_title != title) {
            s_local_music_title = title;
            title_changed = true;
        }
        if (!url.empty()) {
            s_local_music_url = url;
        } else if (!playing && !paused) {
            s_local_music_url.clear();
        }
        /* Invalidate wake-up / camera resume tokens if playback stopped, manually resumed, or switched tracks. */
        if (!playing && !paused) {
            s_should_resume_local_music.store(false, std::memory_order_release);
            s_paused_local_music_url.clear();
            std::lock_guard cam_lock(s_camera_audio_mu);
            s_camera_resume_local = false;
            s_camera_paused_local_url.clear();
        } else if (playing) {
            s_should_resume_local_music.store(false, std::memory_order_release);
            s_paused_local_music_url.clear();
            std::lock_guard cam_lock(s_camera_audio_mu);
            s_camera_resume_local = false;
            s_camera_paused_local_url.clear();
        } else if (paused && !url.empty() && !s_paused_local_music_url.empty() && url != s_paused_local_music_url) {
            s_should_resume_local_music.store(false, std::memory_order_release);
            s_paused_local_music_url.clear();
        }
    }
    if (playing != prev || (playing && title_changed)) {
        ai_agents_refresh_bt_emote_banner();
    }
    if (playing) refresh_local_music_output();
}

void AI_Agents::process_bt_speaker_events()
{
    if (AudioPlaybackHelper::is_available()) {
        auto playback = AudioPlaybackHelper::subscribe_event(AudioPlaybackHelper::EventId::PlayStateChanged,
            [](const std::string &, const std::string &) { refresh_local_music_output(); });
        if (playback.connected()) service_connections_.push_back(std::move(playback));
    }
    auto slot = [this](const std::string &, const std::string & general_event, bool) {
        AgentHelper::GeneralEvent event;
        if (!BROOKESIA_DESCRIBE_STR_TO_ENUM(general_event, event)) {
            BROOKESIA_LOGW("Failed to parse Agent general event: %1%", general_event);
            return;
        }

        if (event == AgentHelper::GeneralEvent::Awake) {
            /* If local/online music is playing when XiaoZhi wakes up, record its session URL and pause cleanly. */
            if (AudioPlaybackHelper::is_available()) {
                auto status_res = AudioPlaybackHelper::call_function_sync<boost::json::object>(
                    AudioPlaybackHelper::FunctionId::GetPlaybackStatus);
                std::string active_url;
                bool active_playing = false;
                if (status_res && status_res->contains("state") && status_res->contains("url")) {
                    const auto &st_str = status_res->at("state").as_string();
                    active_playing = (st_str == "Playing" || st_str == "Starting");
                    active_url = std::string(status_res->at("url").as_string());
                } else {
                    active_playing = s_local_music_playing.load(std::memory_order_acquire);
                    std::lock_guard<std::mutex> lock(s_bt_music_mu);
                    active_url = s_local_music_url;
                }
                if (active_playing && !active_url.empty()) {
                    auto pause_local = AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Pause);
                    if (pause_local) {
                        {
                            std::lock_guard<std::mutex> lock(s_bt_music_mu);
                            s_paused_local_music_url = active_url;
                        }
                        s_should_resume_local_music.store(true, std::memory_order_release);
                    } else {
                        (void)AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Stop);
                        {
                            std::lock_guard<std::mutex> lock(s_bt_music_mu);
                            s_paused_local_music_url.clear();
                        }
                        s_should_resume_local_music.store(false, std::memory_order_release);
                    }
                }
            }
            if (!BtSpeakerHelper::is_available()) {
                return;
            }
            auto state_result = BtSpeakerHelper::call_function_sync<boost::json::object>(
                                    BtSpeakerHelper::FunctionId::GetState
                                );
            if (!state_result) {
                BROOKESIA_LOGW("BtSpeaker GetState failed while handling Agent Awake: %1%", state_result.error());
                return;
            }

            BtSpeakerHelper::State state;
            if (!BROOKESIA_DESCRIBE_FROM_JSON(*state_result, state)) {
                BROOKESIA_LOGW("Failed to parse BtSpeaker state while handling Agent Awake");
                return;
            }
            if (should_resume_bt_speaker_) {
                if (state.is_connected && state.connection &&
                        state.connection->connection_id == paused_bt_connection_id_.load()) {
                    return;
                }
                should_resume_bt_speaker_ = false;
                paused_bt_connection_id_ = -1;
            }
            if (!state.is_music_active || !state.is_connected || !state.connection) {
                return;
            }

            auto pause_result = BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Pause);
            if (!pause_result) {
                BROOKESIA_LOGW("BtSpeaker Pause failed while handling Agent Awake: %1%", pause_result.error());
                return;
            }
            paused_bt_connection_id_ = state.connection->connection_id;
            should_resume_bt_speaker_ = true;
            return;
        }

        if (event == AgentHelper::GeneralEvent::Slept || event == AgentHelper::GeneralEvent::Stopped) {
            if (s_should_resume_local_music.exchange(false, std::memory_order_acq_rel) &&
                    AudioPlaybackHelper::is_available()) {
                std::string expected_url;
                {
                    std::lock_guard<std::mutex> lock(s_bt_music_mu);
                    expected_url = std::move(s_paused_local_music_url);
                    s_paused_local_music_url.clear();
                }
                if (!expected_url.empty() && !s_bt_music_playing.load(std::memory_order_acquire)) {
                    auto status_res = AudioPlaybackHelper::call_function_sync<boost::json::object>(
                        AudioPlaybackHelper::FunctionId::GetPlaybackStatus);
                    if (status_res && status_res->contains("state") && status_res->contains("url") &&
                            status_res->at("state").as_string() == "Paused" &&
                            std::string(status_res->at("url").as_string()) == expected_url) {
                        (void)AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::Resume);
                        ai_agents_refresh_bt_emote_banner();
                    }
                }
            }
        }

        if ((event == AgentHelper::GeneralEvent::Slept || event == AgentHelper::GeneralEvent::Stopped) &&
                should_resume_bt_speaker_) {
            if (s_local_music_playing.load(std::memory_order_acquire)) {
                should_resume_bt_speaker_ = false;
                paused_bt_connection_id_ = -1;
                return;
            }
            auto state_result = BtSpeakerHelper::call_function_sync<boost::json::object>(
                                    BtSpeakerHelper::FunctionId::GetState
                                );
            BtSpeakerHelper::State state;
            if (!state_result || !BROOKESIA_DESCRIBE_FROM_JSON(*state_result, state) || !state.is_started ||
                    !state.is_connected || !state.connection ||
                    state.connection->connection_id != paused_bt_connection_id_.load()) {
                should_resume_bt_speaker_ = false;
                paused_bt_connection_id_ = -1;
                return;
            }
            auto resume_result = BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Resume);
            if (!resume_result) {
                BROOKESIA_LOGW("BtSpeaker Resume failed while handling Agent idle event: %1%", resume_result.error());
                return;
            }
            should_resume_bt_speaker_ = false;
            paused_bt_connection_id_ = -1;
            ai_agents_refresh_bt_emote_banner();
        }
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::GeneralEventHappened, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGW("Failed to subscribe to Agent events for music playback coordination");
    }
    if (!BtSpeakerHelper::is_available()) {
        return;
    }

    auto bt_state_slot = [this](const std::string &, const boost::json::object &state_json) {
        BtSpeakerHelper::State st{};
        if (!BROOKESIA_DESCRIBE_FROM_JSON(state_json, st)) {
            return;
        }
        const bool playing = st.is_connected && st.is_music_active;
        const bool prev_playing = s_bt_music_playing.exchange(playing, std::memory_order_acq_rel);
        bool title_changed = false;
        {
            std::lock_guard<std::mutex> lock(s_bt_music_mu);
            if (s_bt_music_title != st.metadata.title) {
                s_bt_music_title = st.metadata.title;
                title_changed = true;
            }
        }
        if (playing) {
            s_should_resume_local_music.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(s_bt_music_mu);
                s_paused_local_music_url.clear();
            }
            if (!should_resume_bt_speaker_ && (!prev_playing || title_changed)) {
                ai_agents_refresh_bt_emote_banner();
            }
            if (!prev_playing && !should_resume_bt_speaker_) {
                Display::get_instance().send_display_task([]() {
                    auto &display = Display::get_instance();
                    if (display.current_screen_name() == "Emote" &&
                        !WifiProvisioning::get_instance().setup_open() && !watch_intercom::foreground_call() &&
                        !watch_intercom::monitor_page_visible()) {
                        display.trigger_ui_action("OpenMusic");
                    }
                });
            }
        } else if (prev_playing && !should_resume_bt_speaker_) {
            ai_agents_refresh_bt_emote_banner();
        }
    };
    auto bt_state_conn = BtSpeakerHelper::subscribe_event(
                             BtSpeakerHelper::EventId::StateChanged, bt_state_slot
                         );
    if (bt_state_conn.connected()) {
        service_connections_.push_back(std::move(bt_state_conn));
    }

    auto connection_state_slot = [this](
                                     const std::string &, const std::string & state,
                                     const boost::json::object & info
    ) {
        BtSpeakerHelper::ConnectionState connection_state;
        if (!BROOKESIA_DESCRIBE_STR_TO_ENUM(state, connection_state)) return;
        if (connection_state == BtSpeakerHelper::ConnectionState::Disconnected) {
            should_resume_bt_speaker_ = false;
            paused_bt_connection_id_ = -1;
            if (s_bt_music_playing.exchange(false, std::memory_order_acq_rel)) {
                ai_agents_refresh_bt_emote_banner();
            }
        }
    };
    auto bt_connection = BtSpeakerHelper::subscribe_event(
                             BtSpeakerHelper::EventId::ConnectionStateChanged, connection_state_slot
                         );
    if (bt_connection.connected()) {
        service_connections_.push_back(std::move(bt_connection));
    } else {
        BROOKESIA_LOGW("Failed to subscribe to BtSpeaker connection events");
    }
}

void AI_Agents::process_emote_when_general_action_triggered()
{
    auto slot = [this](const std::string & event_name, const std::string & general_action) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), general_action(%2%)", event_name, general_action);

        AgentHelper::GeneralAction general_action_enum;
        auto convert_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(general_action, general_action_enum);
        BROOKESIA_CHECK_FALSE_EXIT(convert_result, "Failed to convert general action: %1%", general_action);

        switch (general_action_enum) {
        case AgentHelper::GeneralAction::TimeSync:
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "winking");
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "同步时间中"
            );
            break;
        case AgentHelper::GeneralAction::Activate:
            if (!s_agent_activated_once.load(std::memory_order_acquire)) {
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "winking");
            }
            break;
        case AgentHelper::GeneralAction::Start:
            s_last_start_us.store(esp_timer_get_time());
            s_agent_awake.store(false, std::memory_order_release);
            s_has_agent_speech_text.store(false, std::memory_order_release);
            is_listening_ = false;
            is_speaking_ = false;
            is_sleeping_ = false;
            is_suspended_ = false;
            is_stopped_ = false;
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "启动小智中"
            );
            break;
        case AgentHelper::GeneralAction::Sleep: {
            is_sleeping_ = true;
            is_listening_ = false;
            is_speaking_ = false;
            s_agent_awake.store(false, std::memory_order_release);
            s_has_agent_speech_text.store(false, std::memory_order_release);
            // A navigation-induced Sleep can arrive after a short swipe has bounced back.
            if (!s_hold_emoji_after_navigation.load()) {
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "sleepy");
            }
            if (!is_suspended()) {
                if (ai_agents_is_any_music_playing()) {
                    ai_agents_refresh_bt_emote_banner();
                } else {
                    EmoteHelper::call_function_async(
                        EmoteHelper::FunctionId::SetEventMessage,
                        BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Idle)
                    );
                }
            }
            break;
        }
        case AgentHelper::GeneralAction::WakeUp:
            /* Only the emote page is allowed to talk to the agent. Push the agent back
             * to sleep instead of suspending it: suspend destroys and resume rebuilds
             * the audio pipeline, which is slow and churns PSRAM. */
            if (!s_conversation_enabled.load()) {
                BROOKESIA_LOGW("Ignoring wake-up: conversation disabled on this page");
                AgentHelper::call_function_async(
                    AgentHelper::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep)
                );
                break;
            }
            /* Ignore spurious AFE detection right after boot, or shortly after an auto-restart. */
            {
                const int64_t now_us = esp_timer_get_time();
                const int64_t last_start_us = s_last_start_us.load();
                if ((now_us < 10000000LL) ||
                    ((last_start_us > 0) && ((now_us - last_start_us) < kPostStartWakeupSuppressUs))) {
                    BROOKESIA_LOGW("Ignoring wake-up during boot/restart window");
                    AgentHelper::call_function_async(
                        AgentHelper::FunctionId::TriggerGeneralAction,
                        BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep)
                    );
                    break;
                }
            }
            s_hold_emoji_after_navigation.store(false);
            s_agent_awake.store(true, std::memory_order_release);
            expression::Emote::get_instance().set_music_active(false);
            s_has_agent_speech_text.store(false, std::memory_order_release);
            s_emote_banner.store(EmoteBanner::None);
            is_sleeping_ = false;
            is_speaking_ = false;
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "唤醒中"
            );
            break;
        case AgentHelper::GeneralAction::Stop:
            s_agent_started.store(false);
            s_pending_agent_restart.store(false);
            is_stopped_ = true;
            is_listening_ = false;
            is_speaking_ = false;
            s_agent_awake.store(false, std::memory_order_release);
            s_has_agent_speech_text.store(false, std::memory_order_release);
            /* Never call HideEmoji here: hiding the eye animation leaves the Emote screen
               blank with only the clock when WiFi reconnects or the agent restarts. */
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "neutral");
            if (ai_agents_is_any_music_playing()) {
                ai_agents_refresh_bt_emote_banner();
            } else {
                EmoteHelper::call_function_async(
                    EmoteHelper::FunctionId::SetEventMessage,
                    BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Idle)
                );
            }
            break;
        default:
            break;
        }
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::GeneralActionTriggered, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent general action triggered event");
    }
}

void AI_Agents::process_emote_when_general_event_happened()
{
    auto slot = [this](const std::string & event_name, const std::string & general_event, bool is_unexpected) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD(
            "Params: event_name(%1%), general_event(%2%), is_unexpected(%3%)", event_name, general_event,
            BROOKESIA_DESCRIBE_TO_STR(is_unexpected)
        );

        AgentHelper::GeneralEvent general_event_enum;
        auto convert_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(general_event, general_event_enum);
        BROOKESIA_CHECK_FALSE_EXIT(convert_result, "Failed to convert general event: %1%", general_event);

        switch (general_event_enum) {
        case AgentHelper::GeneralEvent::TimeSynced: {
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "时间已同步"
            );
            break;
        }
        case AgentHelper::GeneralEvent::Activated: {
            s_agent_activated_once.store(true, std::memory_order_release);
            AgentHelper::call_function_async(AgentHelper::FunctionId::GetTargetAgent,
                [](service::FunctionResult &&result) {
                    if (result.success && result.has_data() &&
                        result.get_data<std::string>() == XiaoZhiHelper::get_name()) {
                        watch_cloud::CloudClient::get_instance().set_xiaozhi_binding("", true);
                    }
                });
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "小智已激活"
            );
            break;
        }
        case AgentHelper::GeneralEvent::Started: {
            s_agent_started.store(true);
            const bool recovered = s_pending_agent_restart.exchange(false);
            ESP_LOGI("VoCatVoice", "Agent ready, recovered=%d emote=%d",
                     (int)recovered, (int)s_conversation_enabled.load());
            s_agent_activated_once.store(true, std::memory_order_release);
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji,
                Display::get_instance().booting() ? "idle" : "neutral");
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "小智已就绪"
            );
            ai_agents_sleep_after_navigation();
            break;
        }
        case AgentHelper::GeneralEvent::Awake: {
            is_sleeping_ = false;
            is_listening_ = true;
            is_speaking_ = false;
            s_agent_awake.store(true, std::memory_order_release);
            expression::Emote::get_instance().set_music_active(false);
            s_has_agent_speech_text.store(false, std::memory_order_release);
            s_emote_banner.store(EmoteBanner::None);
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "neutral");
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "我在听"
            );
            break;
        }
        case AgentHelper::GeneralEvent::Slept: {
            is_sleeping_ = true;
            is_listening_ = false;
            is_speaking_ = false;
            s_agent_awake.store(false, std::memory_order_release);
            if (s_voice_search_active.load(std::memory_order_acquire)) {
                bool stale_slept = false;
                std::string fallback_query;
                uint32_t sid = 0;
                {
                    std::lock_guard lock(s_voice_search_mu);
                    sid = s_voice_search_session_id;
                    if (!s_voice_search_released && !s_voice_search_text_seen &&
                        (esp_timer_get_time() - s_voice_search_press_us) < 900000LL) {
                        stale_slept = true;
                    } else if (s_voice_search_text_seen && !s_voice_search_utterance.empty()) {
                        fallback_query = s_voice_search_is_memo
                                         ? strip_voice_memo_prefixes(s_voice_search_utterance)
                                         : strip_voice_search_fillers(s_voice_search_utterance);
                    }
                }
                if (!stale_slept) {
                    finish_voice_search_internal(sid, fallback_query, "语音搜歌已结束，请重试", false);
                } else {
                    ESP_LOGW("VoCatVoice", "Ignoring stale Slept right after start sid=%lu", static_cast<unsigned long>(sid));
                }
            }
            launch_voice_music();
            s_has_agent_speech_text.store(false, std::memory_order_release);
            if (!s_hold_emoji_after_navigation.load()) {
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "sleepy");
            }
            if (!is_suspended()) {
                if (ai_agents_is_any_music_playing() || ai_agents_xiaozhi_binding_banner_visible()) {
                    ai_agents_refresh_bt_emote_banner();
                } else {
                    EmoteHelper::call_function_async(
                        EmoteHelper::FunctionId::SetEventMessage,
                        BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Idle)
                    );
                }
            }
            break;
        }
        case AgentHelper::GeneralEvent::Stopped: {
            s_agent_started.store(false);
            is_stopped_ = true;
            is_listening_ = false;
            is_speaking_ = false;
            s_agent_awake.store(false, std::memory_order_release);
            if (s_voice_search_active.load(std::memory_order_acquire)) {
                finish_voice_search_internal(0, "", "小智连接中断，请重试", false);
            }
            s_has_agent_speech_text.store(false, std::memory_order_release);
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "neutral");
            if (ai_agents_is_any_music_playing() || ai_agents_xiaozhi_binding_banner_visible()) {
                ai_agents_refresh_bt_emote_banner();
            } else {
                EmoteHelper::call_function_async(
                    EmoteHelper::FunctionId::SetEventMessage, BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Idle)
                );
            }
            break;
        }
        default:
            break;
        }
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::GeneralEventHappened, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent general event happened event");
    }
}

void AI_Agents::process_emote_when_suspend_status_changed()
{
    auto slot = [this](const std::string & event_name, bool is_suspended) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), is_suspended(%2%)", event_name, is_suspended);

        BROOKESIA_LOGI("Suspend status changed to %1%", BROOKESIA_DESCRIBE_TO_STR(is_suspended));

        if (is_suspended) {
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "小智已暂停"
            );
        } else {
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Idle)
            );
        }
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::SuspendStatusChanged, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent suspend status changed event");
    }
}

void AI_Agents::process_emote_when_speaking_status_changed()
{
    auto slot = [this](const std::string & event_name, bool is_speaking) {
        BROOKESIA_LOG_TRACE_GUARD();

        auto speaking_status = BROOKESIA_DESCRIBE_TO_STR(is_speaking);
        BROOKESIA_LOGD(
            "Params: event_name(%1%), is_speaking(%2%)", event_name, speaking_status
        );

        BROOKESIA_LOGI("Speaking status changed to %1%", speaking_status);
        s_agent_speaking.store(is_speaking && !is_inactive(), std::memory_order_release);

        if (is_speaking && s_voice_search_active.load(std::memory_order_acquire)) {
            /* In voice music/memo mode, if XiaoZhi starts talking TTS instead of calling tool,
             * interrupt immediately and use the recognized utterance! */
            std::string fallback_query;
            uint32_t sid = 0;
            {
                std::lock_guard lock(s_voice_search_mu);
                sid = s_voice_search_session_id;
                if (s_voice_search_text_seen && !s_voice_search_utterance.empty()) {
                    fallback_query = s_voice_search_is_memo
                                     ? strip_voice_memo_prefixes(s_voice_search_utterance)
                                     : strip_voice_search_fillers(s_voice_search_utterance);
                }
            }
            if (!fallback_query.empty()) {
                finish_voice_search_internal(sid, fallback_query, "", true);
            }
            return;
        }

        if (is_inactive()) {
            BROOKESIA_LOGD("Agent is inactive, skip");
            return;
        }

        if (is_speaking) {
            is_speaking_ = true;
            is_listening_ = false;
            if (!s_has_agent_speech_text.load(std::memory_order_acquire)) {
                EmoteHelper::call_function_async(
                    EmoteHelper::FunctionId::SetEventMessage,
                    BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Speak)
                );
            }
        } else {
            is_speaking_ = false;
            s_has_agent_speech_text.store(false, std::memory_order_release);
            if (schedule_voice_handoff(0)) {
                is_listening_ = false;
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::HideEventMessage);
            } else if (s_agent_awake.load(std::memory_order_acquire) && !is_inactive()) {
                is_listening_ = true;
                EmoteHelper::call_function_async(
                    EmoteHelper::FunctionId::SetEventMessage,
                    BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "我在听"
                );
            } else if (!is_listening()) {
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::HideEventMessage);
            }
        }
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::SpeakingStatusChanged, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent speaking status changed event");
    }
}

void AI_Agents::process_emote_when_listening_status_changed()
{
    auto slot = [this](const std::string & event_name, bool is_listening) {
        BROOKESIA_LOG_TRACE_GUARD();

        auto listening_status = BROOKESIA_DESCRIBE_TO_STR(is_listening);
        BROOKESIA_LOGD(
            "Params: event_name(%1%), is_listening(%2%)", event_name, listening_status
        );

        BROOKESIA_LOGI("Listening status changed to %1%", listening_status);

        if (is_inactive()) {
            BROOKESIA_LOGD("Agent is inactive, skip");
            return;
        }

        if (is_listening && !voice_handoff_pending()) {
            is_listening_ = true;
            s_has_agent_speech_text.store(false, std::memory_order_release);
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "我在听"
            );
        } else {
            is_listening_ = false;
            if (!is_speaking() && !s_agent_awake.load(std::memory_order_acquire)) {
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::HideEventMessage);
            }
        }
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::ListeningStatusChanged, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent listening status changed event");
    }
}

void AI_Agents::process_emote_when_agent_speaking_text_got()
{
    auto slot = [this](const std::string & event_name, const std::string & text) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), text(%2%)", event_name, text);

        BROOKESIA_LOGI("Got agent speaking text: %1%", text);

        if (s_voice_search_active.load(std::memory_order_acquire)) {
            std::string fallback_query;
            uint32_t sid = 0;
            {
                std::lock_guard lock(s_voice_search_mu);
                sid = s_voice_search_session_id;
                if (s_voice_search_text_seen && !s_voice_search_utterance.empty()) {
                    fallback_query = s_voice_search_is_memo
                                     ? strip_voice_memo_prefixes(s_voice_search_utterance)
                                     : strip_voice_search_fillers(s_voice_search_utterance);
                }
            }
            if (!fallback_query.empty()) {
                finish_voice_search_internal(sid, fallback_query, "", true);
            }
            return;
        }

        if (is_inactive()) {
            BROOKESIA_LOGD("Agent is inactive, skip");
            return;
        }

        s_has_agent_speech_text.store(true, std::memory_order_release);
        const std::string display_text = translate_agent_speaking_text(text);
        EmoteHelper::call_function_async(
            EmoteHelper::FunctionId::SetEventMessage,
            BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Speak), display_text
        );
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::AgentSpeakingTextGot, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent agent speaking text got event");
    }
}

void AI_Agents::process_emote_when_user_speaking_text_got()
{
    auto slot = [this](const std::string & event_name, const std::string & text) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), text(%2%)", event_name, text);

        BROOKESIA_LOGI("Got user speaking text: %1%", text);

        const bool voice_search_now = s_voice_search_active.load(std::memory_order_acquire);
        if (!voice_search_now && is_inactive()) {
            BROOKESIA_LOGD("Agent is inactive, skip");
            return;
        }

        if (voice_search_now) {
            uint32_t sid = 0;
            bool is_memo = false;
            std::function<void(const std::string &, bool)> on_status_copy;
            bool already_released = false;
            {
                std::lock_guard lock(s_voice_search_mu);
                sid = s_voice_search_session_id;
                is_memo = s_voice_search_is_memo;
                s_voice_search_utterance = text;
                s_voice_search_text_seen = true;
                already_released = s_voice_search_released;
                on_status_copy = s_voice_search_on_status;
            }
            ESP_LOGI("VoCatVoice", "ASR sid=%lu memo=%d text='%s'",
                     static_cast<unsigned long>(sid), is_memo ? 1 : 0, text.c_str());
            if (is_memo) {
                std::string memo_txt = strip_voice_memo_prefixes(text);
                if (!memo_txt.empty()) {
                    finish_voice_search_internal(sid, memo_txt, "", true);
                    return;
                }
            }
            if (on_status_copy) {
                std::string preview = "已识别: " + trim_voice_text(text);
                Display::get_instance().send_display_task([cb = std::move(on_status_copy), preview = std::move(preview)]() {
                    cb(preview, false);
                });
            }
            if (auto scheduler = GeneralServices::get_instance().task_scheduler()) {
                scheduler->post_delayed([sid]() {
                    std::string fallback_query;
                    {
                        std::lock_guard lock(s_voice_search_mu);
                        if (!s_voice_search_active.load(std::memory_order_acquire) ||
                            sid != s_voice_search_session_id || !s_voice_search_text_seen) {
                            return;
                        }
                        fallback_query = strip_voice_search_fillers(s_voice_search_utterance);
                    }
                    if (!fallback_query.empty()) {
                        finish_voice_search_internal(sid, fallback_query, "", true);
                    }
                }, already_released ? 350u : 900u);
            }
            return;
        }

        EmoteHelper::call_function_async(
            EmoteHelper::FunctionId::SetEventMessage,
            BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::User), text
        );
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::UserSpeakingTextGot, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent user speaking text got event");
    }
}

void AI_Agents::process_emote_when_coze_event_happened()
{
    if (!CozeHelper::is_available()) {
        return;
    }

    auto slot = [this](const std::string & event_name, const std::string & coze_event) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), coze_event(%2%)", event_name, coze_event);

        CozeHelper::CozeEvent coze_event_enum;
        auto convert_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(coze_event, coze_event_enum);
        BROOKESIA_CHECK_FALSE_EXIT(convert_result, "Failed to convert coze event: %1%", coze_event);

        switch (coze_event_enum) {
        case CozeHelper::CozeEvent::InsufficientCreditsBalance: {
            auto task_func = [this]() {
                BROOKESIA_LOG_TRACE_GUARD();
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "sad");
                EmoteHelper::call_function_async(
                    EmoteHelper::FunctionId::SetEventMessage,
                    BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System),
                    (boost::format(
                         "[Agent] Insufficient credits balance, please top up balance, will restart in %1% seconds..."
                     ) % (agent_restart_delay_s_ - coze_error_show_emote_delay_s_)).str()
                );
            };
            auto result = task_scheduler_->post_delayed(
                              std::move(task_func), coze_error_show_emote_delay_s_ * 1000
                          );
            BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to post restart agent task");
            break;
        }
        default:
            break;
        }
    };
    auto connection = CozeHelper::subscribe_event(CozeHelper::EventId::CozeEventHappened, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent coze event happened event");
    }
}

void AI_Agents::process_emote_when_power_battery_state_changed()
{
    auto slot = [this](const std::string & event_name, const boost::json::object & state) {
        BROOKESIA_LOG_TRACE_GUARD();
        BROOKESIA_LOGD("Params: event_name(%1%), state(%2%)", event_name, state);

        if (!is_inactive()) {
            BROOKESIA_LOGD("Agent is inactive, skip");
        }

        hal::power::BatteryIface::State battery_state;
        auto parse_result = BROOKESIA_DESCRIBE_FROM_JSON(state, battery_state);
        BROOKESIA_CHECK_FALSE_EXIT(parse_result, "Failed to parse power battery state");

        std::string battery_message = "";
        if ((battery_state.charge_state == hal::power::BatteryIface::ChargeState::Unknown) ||
                (battery_state.charge_state == hal::power::BatteryIface::ChargeState::NotCharging)) {
            battery_message = "0,";
        } else {
            battery_message = "1,";
        }
        battery_message += std::to_string(battery_state.percentage.value_or(0));
        BROOKESIA_LOGD("Battery message: %1%", battery_message);

        EmoteHelper::call_function_async(
            EmoteHelper::FunctionId::SetEventMessage, BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Battery),
            battery_message
        );
    };
    auto connection = DeviceHelper::subscribe_event(DeviceHelper::EventId::PowerBatteryStateChanged, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent power battery state changed event");
    }
}

void AI_Agents::process_emote_when_emote_got()
{
    auto slot = [this](const std::string & event_name, std::string emote) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), emote(%2%)", event_name, emote);

        BROOKESIA_LOGI("Got emote: %1%", emote);

        if (is_inactive()) {
            BROOKESIA_LOGD("Agent is sleeping or suspended or stopped, skip");
            return;
        }

        // There is no "cool" emote in the emote.json file, so we need to replace it with "winking"
        if (emote == "cool") {
            emote = "winking";
        }

        EmoteHelper::call_function_async(
            EmoteHelper::FunctionId::InsertAnimation, emote, emote_animation_duration_ms_,
            [](service::FunctionResult &&result) {
                if (!result.success) BROOKESIA_LOGW("Agent expression failed: %1%", result.error_message);
            }
        );
    };
    auto connection = AgentHelper::subscribe_event(AgentHelper::EventId::EmoteGot, slot);
    if (connection.connected()) {
        service_connections_.push_back(std::move(connection));
    } else {
        BROOKESIA_LOGE("Failed to subscribe to Agent emote got event");
    }
}

void AI_Agents::process_emote()
{
    if (!EmoteHelper::is_available()) {
        BROOKESIA_LOGW("Emote service is not available, skip");
        return;
    }

    process_emote_when_general_action_triggered();
    process_emote_when_general_event_happened();
    process_emote_when_suspend_status_changed();
    process_emote_when_speaking_status_changed();
    process_emote_when_listening_status_changed();
    process_emote_when_agent_speaking_text_got();
    process_emote_when_user_speaking_text_got();
    process_emote_when_emote_got();
    process_emote_when_power_battery_state_changed();
    process_emote_when_coze_event_happened();
}

void AI_Agents::process_wifi_events()
{
    auto general_action_triggered_slot =
    [this](const std::string & event_name, const std::string & general_action) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD("Params: event_name(%1%), general_action(%2%)", event_name, general_action);

        WifiHelper::GeneralAction general_action_enum;
        auto convert_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(general_action, general_action_enum);
        BROOKESIA_CHECK_FALSE_EXIT(convert_result, "Failed to convert general action: %1%", general_action);

        std::string emote_message = "";
        lib_utils::TaskScheduler::OnceTask task_func;

        switch (general_action_enum) {
        case WifiHelper::GeneralAction::Start:
            if (!ai_agents_is_any_music_playing()) {
                emote_message = "检测WiFi中";
            }
            break;
        case WifiHelper::GeneralAction::Connect:
            s_wifi_connecting_banner.store(true, std::memory_order_release);
            task_func = [this]() {
                BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

                auto get_ap_result = WifiHelper::call_function_sync<boost::json::object>(
                                         WifiHelper::FunctionId::GetConnectAp
                                     );
                BROOKESIA_CHECK_FALSE_EXIT(get_ap_result, "Failed to get connect AP");

                WifiHelper::ConnectApInfo connect_ap_info;
                auto parse_result = BROOKESIA_DESCRIBE_FROM_JSON(get_ap_result.value(), connect_ap_info);
                BROOKESIA_CHECK_FALSE_EXIT(parse_result, "Failed to parse connect AP info");

                if (connect_ap_info.ssid.empty() || !s_wifi_connecting_banner.load(std::memory_order_acquire)) {
                    return;
                }
                auto emote_message = "正在连接" + connect_ap_info.ssid;
                auto set_emote_result = EmoteHelper::call_function_async(
                                            EmoteHelper::FunctionId::SetEventMessage,
                                            BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), emote_message
                                        );
                BROOKESIA_CHECK_FALSE_EXIT(set_emote_result, "Failed to set event message");
            };
            break;
        case WifiHelper::GeneralAction::Disconnect:
            if (!ai_agents_is_any_music_playing()) {
                emote_message = "正在断开WiFi";
            }
            break;
        case WifiHelper::GeneralAction::Stop:
            s_wifi_connecting_banner.store(false, std::memory_order_release);
            if (!ai_agents_is_any_music_playing()) {
                emote_message = "WiFi已关闭";
            }
            break;
        default:
            break;
        }

        if (!emote_message.empty()) {
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), emote_message
            );
        }
        if (task_func) {
            auto result = task_scheduler_->post(std::move(task_func));
            BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to post task function");
        }
    };
    auto general_action_triggered_connection = WifiHelper::subscribe_event(
                WifiHelper::EventId::GeneralActionTriggered, general_action_triggered_slot
            );
    BROOKESIA_CHECK_FALSE_EXIT(
        general_action_triggered_connection.connected(), "Failed to subscribe to Agent WiFi general action triggered event"
    );
    service_connections_.push_back(std::move(general_action_triggered_connection));

    auto general_event_happened_slot =
    [this](const std::string & event_name, const std::string & wifi_event, bool is_unexpected) {
        BROOKESIA_LOG_TRACE_GUARD();

        BROOKESIA_LOGD(
            "Params: event_name(%1%), wifi_event(%2%), is_unexpected(%3%)", event_name, wifi_event, is_unexpected
        );

        WifiHelper::GeneralEvent wifi_event_enum;
        auto convert_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(wifi_event, wifi_event_enum);
        BROOKESIA_CHECK_FALSE_EXIT(convert_result, "Failed to convert wifi event: %1%", wifi_event);

        std::string emote_message = "";
        lib_utils::TaskScheduler::OnceTask task_func;

        switch (wifi_event_enum) {
        case WifiHelper::GeneralEvent::Connected: {
            s_wifi_connecting_banner.store(false, std::memory_order_release);
            emote_message = "WiFi已连接";
            is_wifi_connected_ = true;
            task_func = [this]() {
                BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
                if (!WifiProvisioning::get_instance().portal_using_http_port()) {
                    web::WebConsole::get_instance().start();
                }
                watch_cloud::CloudClient::get_instance().start();
                BROOKESIA_CHECK_FALSE_EXIT(start_agent(), "Failed to start agent");
            };
            break;
        }
        case WifiHelper::GeneralEvent::Disconnected: {
            s_wifi_connecting_banner.store(false, std::memory_order_release);
            watch_cloud::CloudClient::get_instance().clear_xiaozhi_binding();
            if (!ai_agents_is_any_music_playing()) {
                emote_message = is_unexpected ? "检测WiFi中" : "WiFi已断开";
            }
            is_wifi_connected_ = false;
            task_func = [this]() {
                BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
                web::WebConsole::get_instance().stop();
                watch_cloud::CloudClient::get_instance().stop();
                stop_agent();
            };
            break;
        }
        default:
            break;
        }

        if (!emote_message.empty()) {
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), emote_message
            );
        }
        if (task_func) {
            auto result = task_scheduler_->post(std::move(task_func));
            BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to post task function");
        }
    };
    auto general_event_happened_connection = WifiHelper::subscribe_event(
                WifiHelper::EventId::GeneralEventHappened, general_event_happened_slot
            );
    BROOKESIA_CHECK_FALSE_EXIT(
        general_event_happened_connection.connected(), "Failed to subscribe to Agent WiFi general event happened event"
    );
    service_connections_.push_back(std::move(general_event_happened_connection));

    auto scan_state_changed_slot = [this](const std::string &, bool is_running) {
        if (is_running && !is_wifi_connected_ && !s_wifi_connecting_banner.load(std::memory_order_acquire) &&
            !ai_agents_is_any_music_playing() && EmoteHelper::is_available()) {
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System),
                std::string("检测WiFi中")
            );
        }
    };
    auto scan_state_conn = WifiHelper::subscribe_event(
        WifiHelper::EventId::ScanStateChanged, scan_state_changed_slot);
    if (scan_state_conn.connected()) {
        service_connections_.push_back(std::move(scan_state_conn));
    }

}

boost::json::object AI_Agents::get_agent_coze_info()
{
#if CONFIG_EXAMPLE_AGENTS_ENABLE_COZE
    CozeHelper::Info coze_info {
        .authorization = {
            .session_name = "",
            .device_id = "",
            .custom_consumer = "",
            .app_id = CONFIG_EXAMPLE_AGENTS_COZE_APP_ID,
            .user_id = "",
            .public_key = CONFIG_EXAMPLE_AGENTS_COZE_PUBLIC_KEY,
            .private_key = std::string(
                coze_private_key_pem_start, coze_private_key_pem_end - coze_private_key_pem_start
            ) + "\0",
        },
        .robots = {
#if CONFIG_EXAMPLE_AGENTS_COZE_BOT1_ENABLE
            {
                .name = CONFIG_EXAMPLE_AGENTS_COZE_BOT1_NAME,
                .bot_id = CONFIG_EXAMPLE_AGENTS_COZE_BOT1_ID,
                .voice_id = CONFIG_EXAMPLE_AGENTS_COZE_BOT1_VOICE_ID,
                .description = CONFIG_EXAMPLE_AGENTS_COZE_BOT1_DESCRIPTION,
            },
#endif // CONFIG_EXAMPLE_AGENTS_COZE_BOT1_ENABLE
#if CONFIG_EXAMPLE_AGENTS_COZE_BOT2_ENABLE
            {
                .name = CONFIG_EXAMPLE_AGENTS_COZE_BOT2_NAME,
                .bot_id = CONFIG_EXAMPLE_AGENTS_COZE_BOT2_ID,
                .voice_id = CONFIG_EXAMPLE_AGENTS_COZE_BOT2_VOICE_ID,
                .description = CONFIG_EXAMPLE_AGENTS_COZE_BOT2_DESCRIPTION,
            },
#endif // CONFIG_EXAMPLE_AGENTS_COZE_BOT2_ENABLE
        },
    };
    return BROOKESIA_DESCRIBE_TO_JSON(coze_info).as_object();
#else
    return boost::json::object {};
#endif // CONFIG_EXAMPLE_AGENTS_ENABLE_COZE
}

boost::json::object AI_Agents::get_agent_openai_info()
{
#if CONFIG_EXAMPLE_AGENTS_ENABLE_OPENAI
    OpenaiHelper::Info openai_info {
        .model = CONFIG_EXAMPLE_AGENTS_OPENAI_MODEL,
        .api_key = CONFIG_EXAMPLE_AGENTS_OPENAI_API_KEY,
        .voice = CONFIG_EXAMPLE_AGENTS_OPENAI_VOICE,
    };
    return BROOKESIA_DESCRIBE_TO_JSON(openai_info).as_object();
#else
    return boost::json::object {};
#endif // CONFIG_EXAMPLE_AGENTS_ENABLE_OPENAI
}

namespace {

static bool add_camera_mcp_tool()
{
    if (!VideoEncoderHelper::is_available()) {
        BROOKESIA_LOGW("Video encoder service is not available");
        return false;
    }

    std::string error_message;
    CameraDeviceInfo device_info;
    if (!get_camera_device_info(device_info, error_message)) {
        BROOKESIA_LOGW("Camera device is not available: %1%", error_message);
        return false;
    }
    if (!VideoDecoderHelper::is_available()) {
        BROOKESIA_LOGW("Video decoder service is not available, camera preview will be disabled");
    }

    mcp_utils::CustomTool camera_open_tool = {
        .schema = {
            .name = CAMERA_OPEN_TOOL_NAME,
            .description = "仅打开相机预览。拍照请调用 Camera.TakePhoto。看看我在做什么、看看我、识别画面请调用 Camera.Inspect。",
            .require_scheduler = false,
        },
        .callback = camera_open_callback,
    };
    mcp_utils::CustomTool camera_close_tool = {
        .schema = {
            .name = CAMERA_CLOSE_TOOL_NAME,
            .description = "Close the board camera and return to the emote display.",
            .require_scheduler = false,
        },
        .callback = camera_close_callback,
    };
    mcp_utils::CustomTool camera_take_photo_tool = {
        .schema = {
            .name = CAMERA_TAKE_PHOTO_TOOL_NAME,
            .description = "拍照、拍一张：实际拍摄并保存到相册，再把照片发给小智识图，最后回表情页。用户明确要求只保存、不发送时，设 SaveOnly 为 true。",
            .parameters = {
                {
                    .name = CAMERA_TOOL_PARAM_QUESTION,
                    .description = "用户附带的识图问题。普通拍照可省略。",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string()),
                },
                {
                    .name = "SaveOnly",
                    .description = "Only save locally if explicitly requested.",
                    .type = service::FunctionValueType::Boolean,
                    .default_value = service::FunctionValue(false),
                },
            },
            .require_scheduler = false,
        },
        .callback = camera_take_photo_callback,
    };
    mcp_utils::CustomTool camera_inspect_tool = {
        .schema = {
            .name = CAMERA_INSPECT_TOOL_NAME,
            .description = "回答看看我在干什么、看看镜头前有什么等问题。自动打开相机、拍一帧给小智识图并返回表情页。",
            .parameters = {{
                .name = CAMERA_TOOL_PARAM_QUESTION,
                .description = "用户想确认的画面内容，例如镜头前的人在做什么。",
                .type = service::FunctionValueType::String,
                .default_value = service::FunctionValue(std::string("镜头前的人在做什么？")),
            }},
            .require_scheduler = false,
        },
        .callback = camera_inspect_callback,
    };
    std::vector<mcp_utils::CustomTool> camera_tools;
    camera_tools.push_back(std::move(camera_open_tool));
    camera_tools.push_back(std::move(camera_close_tool));
    camera_tools.push_back(std::move(camera_take_photo_tool));
    camera_tools.push_back(std::move(camera_inspect_tool));

    auto result = XiaoZhiHelper::call_function_sync<boost::json::array>(
                      XiaoZhiHelper::FunctionId::AddMCP_ToolsWithCustomFunction,
                      BROOKESIA_DESCRIBE_TO_JSON(camera_tools).as_array()
                  );
    if (!result) {
        BROOKESIA_LOGE("Failed to add camera MCP tool: %1%", result.error());
        return false;
    }

    BROOKESIA_LOGI("Added XiaoZhi camera MCP tools: %1%", result.value());
    BROOKESIA_LOGI(
        "Camera MCP uses device info: id(%1%), name(%2%), path(%3%)",
        device_info.id, device_info.name, device_info.device_path
    );
    return true;
}

static bool wait_for_camera_ui_ready(std::string &error_message)
{
    const int64_t deadline_us = esp_timer_get_time() + CAMERA_UI_READY_TIMEOUT_MS * 1000LL;

    while (esp_timer_get_time() < deadline_us) {
        if (Display::get_instance().current_screen_name() == "Camera" && camera_capture::is_running() &&
                camera_capture::frame_count() > 0) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }

    error_message = "Camera preview did not become ready in time";
    return false;
}

static bool capture_jpeg_from_camera_ui(std::vector<uint8_t> &frame_data, std::string &error_message,
                                      std::shared_ptr<uint16_t> *review)
{
    uint16_t *rgb_buf = nullptr;
    int w = 0;
    int h = 0;
    if (!camera_capture::capture_hd_snapshot(&rgb_buf, &w, &h, 1200) || rgb_buf == nullptr) {
        rgb_buf = static_cast<uint16_t *>(heap_caps_aligned_alloc(
            camera_capture::kFrameAlign, camera_capture::kFrameBytes, MALLOC_CAP_SPIRAM));
        if (rgb_buf == nullptr) {
            error_message = "Out of PSRAM for camera snapshot";
            return false;
        }
        if (!camera_capture::get_frame(rgb_buf, camera_capture::kOutWidth)) {
            heap_caps_free(rgb_buf);
            error_message = "Failed to grab camera frame";
            return false;
        }
        w = camera_capture::kOutWidth;
        h = camera_capture::kOutHeight;
    }

    uint8_t *jpg = nullptr;
    size_t jpg_size = 0;
    const bool encoded = hw_jpeg::encode_rgb565(rgb_buf, w, h, 78, &jpg, &jpg_size) &&
                         jpg != nullptr && jpg_size > 0;
    if (encoded && review) {
        auto *pixels = static_cast<uint16_t *>(heap_caps_calloc(1, camera_capture::kFrameBytes, MALLOC_CAP_SPIRAM));
        if (pixels) {
            constexpr int side = camera_capture::kOutWidth;
            const int out_w = side * w / std::max(w, h);
            const int out_h = side * h / std::max(w, h);
            for (int y = 0; y < out_h; ++y) {
                auto *row = pixels + ((side - out_h) / 2 + y) * side + (side - out_w) / 2;
                for (int x = 0; x < out_w; ++x) row[x] = rgb_buf[(y * h / out_h) * w + x * w / out_w];
            }
            *review = std::shared_ptr<uint16_t>(pixels, heap_caps_free);
        }
    }
    heap_caps_free(rgb_buf);
    if (!encoded) {
        if (jpg != nullptr) {
            heap_caps_free(jpg);
        }
        error_message = "Hardware JPEG encoding failed";
        return false;
    }

    frame_data.assign(jpg, jpg + jpg_size);
    heap_caps_free(jpg);
    BROOKESIA_LOGI("Captured MCP photo from Camera UI: %1%x%2%, %3% bytes", w, h, frame_data.size());
    return true;
}

static service::FunctionResult camera_open_callback(service::FunctionParameterMap &&params)
{
    BROOKESIA_LOG_TRACE_GUARD();

    (void)params;
    // Starting the Camera screen ends the legacy preview under camera_mutex.
    // Keep that lock available to the capture worker while waiting for a frame.
    std::lock_guard<std::mutex> lock(camera_mcp_mutex);

    show_emote_system_hint("正在打开摄像头...");
    std::string active_app;
    std::string error_message;
    if (!Display::get_instance().open_app("camera", active_app, error_message, true)) {
        BROOKESIA_LOGE("Failed to open Camera screen: %1%", error_message);
        return make_camera_error_result(error_message);
    }

    const bool ready = wait_for_camera_ui_ready(error_message);
    end_voice_after_page_reply();
    if (!ready) {
        BROOKESIA_LOGW("Camera UI preview did not start: %1%", error_message);
        return make_camera_error_result(error_message);
    }

    ESP_LOGI("VoCatCamera", "MCP camera open: preview ready");
    return service::FunctionResult {
        .success = true,
        .data = service::FunctionValue(std::string("Camera opened")),
    };
}

static service::FunctionResult camera_close_callback(service::FunctionParameterMap &&params)
{
    BROOKESIA_LOG_TRACE_GUARD();

    (void)params;
    std::lock_guard<std::mutex> lock(camera_mcp_mutex);

    show_emote_system_hint("关闭相机中");
    camera_preview::end();

    std::string active_app;
    std::string error_message;
    if (!Display::get_instance().open_app("emote", active_app, error_message, true)) {
        BROOKESIA_LOGW("Failed to return Display to Emote screen: %1%", error_message);
        (void)Display::get_instance().show_emote();
    }

    return service::FunctionResult {
        .success = true,
        .data = service::FunctionValue(std::string("Camera closed")),
    };
}

static service::FunctionResult explain_camera_photo(std::vector<uint8_t> photo, const std::string &question)
{
    struct Request {
        std::vector<uint8_t> photo;
        service::FunctionResult result;
        SemaphoreHandle_t done = xSemaphoreCreateBinary();
        ~Request() { if (done) vSemaphoreDelete(done); }
    };
    auto request = std::make_shared<Request>();
    if (!request->done) return make_camera_error_result("XiaoZhi image recognition is busy");
    request->photo = std::move(photo);
    // The completion keeps the JPEG alive even if the caller's wait times out.
    const bool queued = XiaoZhiHelper::call_function_async(
        XiaoZhiHelper::FunctionId::ExplainImage,
        service::RawBuffer(request->photo.data(), request->photo.size()), question,
        [request](service::FunctionResult &&value) {
            request->result = std::move(value);
            xSemaphoreGive(request->done);
        });
    if (!queued || xSemaphoreTake(request->done, pdMS_TO_TICKS(CAMERA_EXPLAIN_TIMEOUT_MS)) != pdTRUE) {
        return make_camera_error_result("XiaoZhi image recognition did not respond");
    }
    return std::move(request->result);
}

static service::FunctionResult capture_camera_photo(bool save, bool send, const std::string &question)
{
    BROOKESIA_LOG_TRACE_GUARD();

    std::unique_lock<std::mutex> lock(camera_mcp_mutex);
    const auto started_us = esp_timer_get_time();

    show_emote_system_hint("正在打开摄像头...");
    std::string active_app;
    std::string error_message;
    if (!Display::get_instance().open_app("camera", active_app, error_message, true)) {
        error_message = "Camera capture failed: " + error_message;
        BROOKESIA_LOGE("%1%", error_message);
        return make_camera_error_result(error_message);
    }

    auto return_to_emote = []() {
        std::string active;
        std::string err;
        if (!Display::get_instance().open_app("emote", active, err, true)) {
            BROOKESIA_LOGW("Failed to return Display to Emote after photo: %1%", err);
            (void)Display::get_instance().show_emote();
        }
    };
    lib_utils::FunctionGuard return_emote_guard(return_to_emote);

    if (!wait_for_camera_ui_ready(error_message)) {
        error_message = "Camera capture failed: " + error_message;
        BROOKESIA_LOGE("%1%", error_message);
        return make_camera_error_result(error_message);
    }

    std::vector<uint8_t> frame_data;
    std::shared_ptr<uint16_t> review;
    if (!capture_jpeg_from_camera_ui(frame_data, error_message, save ? &review : nullptr)) {
        error_message = "Camera capture failed: " + error_message;
        BROOKESIA_LOGE("%1%", error_message);
        return make_camera_error_result(error_message);
    }

    if (!review || !Display::get_instance().show_captured_photo(std::move(review))) return_to_emote();
    return_emote_guard.release();
    lock.unlock();

    bool saved = false;
    if (save) {
        std::string path;
        saved = storage::save_photo(frame_data.data(), frame_data.size(), path);
        if (saved) {
            ESP_LOGI("VoCatCamera", "MCP photo saved (%u bytes, %lld ms)",
                     static_cast<unsigned>(frame_data.size()), (esp_timer_get_time() - started_us) / 1000);
        }
    }
    if (!send) {
        if (!saved) return make_camera_error_result("照片保存失败，请检查可用空间");
        show_emote_system_hint("照片已保存");
        return service::FunctionResult{
            .success = true,
            .data = service::FunctionValue(std::string("已拍照并保存到设备相册")),
        };
    }

    show_emote_system_hint("正在分析画面...");

    auto explanation = explain_camera_photo(std::move(frame_data), question);
    const std::string *description = explanation.data ? std::get_if<std::string>(&*explanation.data) : nullptr;
    if (!explanation.success || !description || description->empty()) {
        error_message = "Vision recognition failed: " + explanation.error_message;
        BROOKESIA_LOGE("%1%", error_message);
        show_emote_system_hint("识图失败");
        if (saved) {
            return service::FunctionResult{
                .success = true,
                .data = service::FunctionValue(std::string("已保存照片，但发送给小智识图失败。")),
            };
        }
        return make_camera_error_result(error_message);
    }
    ESP_LOGI("VoCatCamera", "MCP vision response received (saved=%d)", saved);
    const std::string status = save ? (saved ? "照片已保存并发送给小智。" : "照片已发送给小智，相册保存失败。") : "";
    return service::FunctionResult {
        .success = true,
        .data = service::FunctionValue(status + *description),
    };
}

static service::FunctionResult camera_take_photo_callback(service::FunctionParameterMap &&params)
{
    const auto it = params.find("SaveOnly");
    const auto *save_only = it != params.end() ? std::get_if<bool>(&it->second) : nullptr;
    return capture_camera_photo(true, !(save_only && *save_only), get_camera_question(params));
}

static service::FunctionResult camera_inspect_callback(service::FunctionParameterMap &&params)
{
    return capture_camera_photo(false, true, get_camera_question(params));
}

static bool ensure_camera_video_encoder_started(std::string &error_message)
{
    if (camera_video_encoder_started) {
        return true;
    }

    if (!camera_capture::release_stopped_session()) {
        error_message = "Camera is busy with preview or frame conversion";
        return false;
    }

    if (!VideoEncoderHelper::is_available()) {
        error_message = "Video encoder service is not available";
        return false;
    }


    CameraDeviceInfo device_info;
    if (!get_camera_device_info(device_info, error_message)) {
        return false;
    }
    const auto &device_path = device_info.device_path;


    if (!camera_video_encoder_binding.is_valid()) {
        auto binding = service::ServiceManager::get_instance().bind(VideoEncoderHelper::get_name().data());
        if (!binding.is_valid()) {
            error_message = "Bind video encoder service failed";
            return false;
        }
        camera_video_encoder_binding = std::move(binding);
    }


    if (!subscribe_camera_frame_event(error_message)) {
        return false;
    }


    auto encoder_config = make_camera_encoder_config(device_info);
    auto open_result = VideoEncoderHelper::call_function_sync(
                           VideoEncoderHelper::FunctionId::Open,
                           BROOKESIA_DESCRIBE_TO_JSON(encoder_config).as_object()
                       );
    if (!open_result) {
        error_message = "Open camera video encoder failed: " + open_result.error();
        return false;
    }


    auto start_result = VideoEncoderHelper::call_function_sync(VideoEncoderHelper::FunctionId::Start);
    if (!start_result) {
        auto close_result = VideoEncoderHelper::call_function_sync(VideoEncoderHelper::FunctionId::Close);
        if (!close_result) {
            BROOKESIA_LOGE("Failed to close camera video encoder after start failure: %1%", close_result.error());
        }
        error_message = "Start camera video encoder failed: " + start_result.error();
        return false;
    }


    camera_video_encoder_started = true;
    BROOKESIA_LOGI(
        "Camera video encoder started: device(%1%), preview(%2%x%3%)",
        device_path,
        get_camera_preview_width(),
        get_camera_preview_height()
    );

    return true;
}

static bool ensure_camera_video_decoder_started(std::string &error_message)
{
    if (camera_video_decoder_started.load()) {
        return true;
    }

    if (!VideoDecoderHelper::is_available()) {
        error_message = "Video decoder service is not available";
        return false;
    }
    if (Display::get_instance().output_name().empty()) {
        error_message = "Display output is not initialized";
        return false;
    }
    if ((Display::get_instance().width() == 0) || (Display::get_instance().height() == 0)) {
        error_message = "Display output size is invalid";
        return false;
    }

    if (!camera_video_decoder_binding.is_valid()) {
        auto binding = service::ServiceManager::get_instance().bind(VideoDecoderHelper::get_name().data());
        if (!binding.is_valid()) {
            error_message = "Bind video decoder service failed";
            return false;
        }
        camera_video_decoder_binding = std::move(binding);
    }

    auto decoder_config = make_camera_decoder_config();
    auto open_result = VideoDecoderHelper::call_function_sync(
                           VideoDecoderHelper::FunctionId::Open,
                           BROOKESIA_DESCRIBE_TO_JSON(decoder_config).as_object()
                       );
    if (!open_result) {
        error_message = "Open camera video decoder failed: " + open_result.error();
        return false;
    }

    auto start_result = VideoDecoderHelper::call_function_sync(VideoDecoderHelper::FunctionId::Start);
    if (!start_result) {
        auto close_result = VideoDecoderHelper::call_function_sync(VideoDecoderHelper::FunctionId::Close);
        if (!close_result) {
            BROOKESIA_LOGE("Failed to close camera video decoder after start failure: %1%", close_result.error());
        }
        error_message = "Start camera video decoder failed: " + start_result.error();
        return false;
    }

    camera_video_decoder_started.store(true);
    BROOKESIA_LOGI(
        "Camera video decoder preview started: output(%1%, %2%x%3%), preview(%4%x%5% at %6%,%7%)",
        Display::get_instance().output_name(),
        Display::get_instance().width(),
        Display::get_instance().height(),
        get_camera_preview_width(),
        get_camera_preview_height(),
        get_camera_preview_x(),
        get_camera_preview_y()
    );

    return true;
}

static void close_camera_video_pipeline()
{
    if (camera_video_decoder_started.exchange(false)) {
        auto close_result = VideoDecoderHelper::call_function_sync(VideoDecoderHelper::FunctionId::Close);
        if (!close_result) {
            BROOKESIA_LOGW("Failed to close camera video decoder: %1%", close_result.error());
        }
    }

    if (camera_video_encoder_started) {
        auto close_result = VideoEncoderHelper::call_function_sync(VideoEncoderHelper::FunctionId::Close);
        if (!close_result) {
            BROOKESIA_LOGW("Failed to close camera video encoder: %1%", close_result.error());
        }
        camera_video_encoder_started = false;
    }
}

static bool fetch_camera_frame(std::vector<uint8_t> &frame_data, std::string &error_message)
{
    std::unique_lock<std::mutex> lock(camera_frame_mutex);
    auto got_frame = camera_frame_cv.wait_for(lock, std::chrono::milliseconds(CAMERA_FETCH_TIMEOUT_MS), []() {
        return camera_frame_ready;
    });
    if (!got_frame) {
        error_message = "Wait camera stream frame timed out";
        return false;
    }
    if (camera_frame_data.empty()) {
        error_message = "Camera frame is empty";
        return false;
    }

    frame_data = std::move(camera_frame_data);
    camera_frame_ready = false;

    return true;
}

static bool get_camera_device_info(CameraDeviceInfo &device_info, std::string &error_message)
{
    auto result = DeviceHelper::call_function_sync<boost::json::array>(DeviceHelper::FunctionId::GetCameraDeviceInfos);
    if (!result) {
        error_message = "Get camera device infos failed: " + result.error();
        return false;
    }

    DeviceHelper::CameraDeviceInfos device_infos;
    if (!BROOKESIA_DESCRIBE_FROM_JSON(result.value(), device_infos)) {
        error_message = "Failed to parse camera device infos";
        return false;
    }

    for (const auto &info : device_infos) {
        if (!info.device_path.empty()) {
            device_info = info;
            return true;
        }
    }

    if (device_infos.empty()) {
        error_message = "Camera device info is not available";
    } else {
        error_message = "Camera device info list does not contain a valid path";
    }
    return false;
}

static bool subscribe_camera_frame_event(std::string &error_message)
{
    if (camera_frame_ready_connection.connected()) {
        return true;
    }

    auto connection = VideoEncoderHelper::subscribe_event(
                          VideoEncoderHelper::EventId::StreamSinkFrameReady, on_camera_stream_frame_ready
                      );
    if (!connection.connected()) {
        error_message = "Subscribe camera frame event failed";
        return false;
    }

    camera_frame_ready_connection = std::move(connection);

    return true;
}

static uint16_t get_camera_output_width()
{
    return static_cast<uint16_t>(Display::get_instance().width());
}

static uint16_t get_camera_output_height()
{
    return static_cast<uint16_t>(Display::get_instance().height());
}

static uint16_t get_camera_preview_width()
{
    return CAMERA_PREVIEW_WIDTH;
}

static uint16_t get_camera_preview_height()
{
    return CAMERA_PREVIEW_HEIGHT;
}

static uint32_t get_camera_preview_x()
{
    const auto output_width = get_camera_output_width();
    const auto preview_width = get_camera_preview_width();
    if (output_width < preview_width) {
        return 0;
    }

    return (output_width - preview_width) / 2;
}

static uint32_t get_camera_preview_y()
{
    const auto output_height = get_camera_output_height();
    const auto preview_height = get_camera_preview_height();
    if (output_height < preview_height) {
        return 0;
    }

    return (output_height - preview_height) / 2;
}

static std::optional<VideoHelper::EncoderSinkFormat> select_camera_source_format(
    const std::vector<VideoHelper::EncoderSinkFormat> &supported_formats
)
{
    // Prefer raw source formats the capture pipeline can convert/encode efficiently.
    // The order reflects common DVP/MIPI sensor outputs (e.g. OV3660 emits YUYV).
    static constexpr VideoHelper::EncoderSinkFormat preferred[] = {
        VideoHelper::EncoderSinkFormat::YUV422,
        VideoHelper::EncoderSinkFormat::RGB565,
        VideoHelper::EncoderSinkFormat::O_UYY_E_VYY,
        VideoHelper::EncoderSinkFormat::YUV420,
    };

    for (auto format : preferred) {
        if (std::find(supported_formats.begin(), supported_formats.end(), format) != supported_formats.end()) {
            return format;
        }
    }

    return std::nullopt;
}

static VideoHelper::EncoderConfig make_camera_encoder_config(const CameraDeviceInfo &device_info)
{
    const auto preview_width = get_camera_preview_width();
    const auto preview_height = get_camera_preview_height();

    auto source = VideoHelper::EncoderSourceConfig{
        .device_path = device_info.device_path,
        .fixed_width = preview_width,
        .fixed_height = preview_height,
        .v4l2_buffer_count = CAMERA_V4L2_BUFFER_COUNT,
    };

    // Pick a fixed source format from the formats the camera actually reports. When the
    // list is empty (older HAL or enumeration failed), leave it unset and let the capture
    // pipeline auto-negotiate.
    auto selected_format = select_camera_source_format(device_info.supported_formats);
    if (selected_format.has_value()) {
        source.fixed_format = selected_format.value();
    }

    /* Use the sensor's native preview size for the MJPEG sink: the capture pipeline then
     * only has to run the PPA on 640x480, which the DVP port can sustain. */
    const auto sink_format = VideoHelper::EncoderSinkFormat::MJPEG;
    const uint16_t sink_width = get_camera_output_width();
    const uint16_t sink_height = get_camera_output_height();
    (void)preview_width;
    (void)preview_height;

    return VideoHelper::EncoderConfig{
        .sinks = std::vector<VideoHelper::EncoderSinkInfo>({
            {
                .format = sink_format,
                .width = sink_width,
                .height = sink_height,
                .fps = CAMERA_PHOTO_FPS,
            },
        }),
        .enable_stream_mode = true,
        .source = source,
    };
}

static VideoHelper::DecoderConfig make_camera_decoder_config()
{
    return VideoHelper::DecoderConfig{
        .width = get_camera_preview_width(),
        .height = get_camera_preview_height(),
        .source_format = VideoHelper::DecoderSourceFormat::MJPEG,
        .enable_stream_mode = true,
        .enable_hw_acceleration = true,
        .display = VideoHelper::DecoderDisplayConfig{
            .output_name = "",
            .source_name = std::string(VideoHelper::DISPLAY_SOURCE_NAME),
            .source_role = std::string(VideoHelper::DISPLAY_SOURCE_ROLE),
            .x = get_camera_preview_x(),
            .y = get_camera_preview_y(),
            .draw_timeout_ms = 1000,
            .publish_sink_event = false,
        },
    };
}

static void reset_camera_frame_state()
{
    std::lock_guard<std::mutex> lock(camera_frame_mutex);
    camera_frame_data.clear();
    camera_frame_ready = false;
}

static void on_camera_stream_frame_ready(
    const std::string &event_name, double sink_index, const boost::json::object &sink_info,
    const service::RawBuffer &frame
)
{
    BROOKESIA_LOG_TRACE_GUARD();

    (void)event_name;
    {
        static std::atomic_int dbg_frames{0};
        int n = dbg_frames.fetch_add(1);
        if (n < 6) {
            BROOKESIA_LOGI("frame event: sink_index=%1%, size=%2%, info=%3%",
                           sink_index, frame.data_size, boost::json::serialize(sink_info));
        }
    }
    (void)sink_info;
    if (static_cast<int>(sink_index) != CAMERA_SINK_INDEX) {
        return;
    }

    if (camera_preview_enabled.load() && (frame.data_ptr != nullptr) && (frame.data_size > 0)) {
        std::lock_guard<std::mutex> preview_lock(camera_preview_mutex);
        if (camera_preview_frame_seq == 0) {
            BROOKESIA_LOGI("camera preview first frame: %1% bytes, sink_info: %2%",
                           frame.data_size, boost::json::serialize(sink_info));
        }
        camera_preview_frame.assign(frame.data_ptr, frame.data_ptr + frame.data_size);
        camera_preview_frame_seq++;
    }

    bool notify_frame = false;
    if ((frame.data_ptr != nullptr) && (frame.data_size > 0)) {
        std::lock_guard<std::mutex> lock(camera_frame_mutex);
        if (camera_frame_data.empty()) {
            camera_frame_data.assign(frame.data_ptr, frame.data_ptr + frame.data_size);
            camera_frame_ready = true;
            notify_frame = true;
        }
    }
    if (notify_frame) {
        camera_frame_cv.notify_all();
    }

    if (camera_video_decoder_started.load() && (frame.data_ptr != nullptr) && (frame.data_size > 0)) {
        auto feed_result = VideoDecoderHelper::call_function_sync(VideoDecoderHelper::FunctionId::FeedFrame, frame);
        if (!feed_result) {
            BROOKESIA_LOGW("Failed to feed camera frame to video decoder: %1%", feed_result.error());
        }
    }
}

static service::FunctionResult make_camera_error_result(const std::string &error_message)
{
    return service::FunctionResult {
        .success = false,
        .error_message = error_message,
    };
}

static std::string get_camera_question(const service::FunctionParameterMap &params)
{
    auto question_it = params.find(CAMERA_TOOL_PARAM_QUESTION);
    if (question_it == params.end()) {
        return CAMERA_DEFAULT_QUESTION;
    }

    auto question = std::get_if<std::string>(&question_it->second);
    if ((question == nullptr) || question->empty()) {
        return CAMERA_DEFAULT_QUESTION;
    }

    return *question;
}

static std::string get_string_param(const service::FunctionParameterMap &params, const char *name,
                                    const std::string &fallback = "")
{
    auto it = params.find(name);
    if (it == params.end()) {
        return fallback;
    }
    if (const auto *s = std::get_if<std::string>(&it->second)) {
        return *s;
    }
    return fallback;
}

static double get_number_param(const service::FunctionParameterMap &params, const char *name, double fallback = 0.0)
{
    auto it = params.find(name);
    if (it == params.end()) {
        return fallback;
    }
    if (const auto *d = std::get_if<double>(&it->second)) {
        return *d;
    }
    return fallback;
}

static boost::json::object track_to_json(const media::TrackItem &t)
{
    return boost::json::object{
        {"track_id", t.track_id},
        {"title", t.title},
        {"artist", t.artist},
        {"source", media::music_source_name(t.source)},
        {"downloaded", t.downloaded},
    };
}

static boost::json::object snapshot_to_json(const media::MusicSnapshot &s)
{
    const char *dl_state = "idle";
    switch (s.download.state) {
    case media::DownloadState::Downloading: dl_state = "downloading"; break;
    case media::DownloadState::Paused: dl_state = "paused"; break;
    case media::DownloadState::Done: dl_state = "done"; break;
    case media::DownloadState::Error: dl_state = "error"; break;
    default: break;
    }
    return boost::json::object{
        {"source", media::music_source_name(s.source)},
        {"state", media::play_status_name(s.state)},
        {"track_id", s.track_id},
        {"title", s.title},
        {"artist", s.artist},
        {"elapsed_ms", static_cast<int64_t>(s.elapsed_ms)},
        {"duration_ms", static_cast<int64_t>(s.duration_ms)},
        {"buffering", s.buffering},
        {"buffer_percent", s.buffer_percent},
        {"buffer_bytes", static_cast<int64_t>(s.buffer_bytes)},
        {"buffer_capacity", static_cast<int64_t>(s.buffer_capacity)},
        {"volume", s.volume},
        {"bt_connected", s.bt_connected},
        {"can_pause", s.can_pause},
        {"can_resume", s.can_resume},
        {"can_download", s.can_download},
        {"download_state", dl_state},
        {"download_percent", s.download.percent},
    };
}

static service::FunctionResult app_open_callback(service::FunctionParameterMap &&params)
{
    const std::string app_id = get_string_param(params, "app_id");
    show_emote_system_hint(app_id_to_cn_hint(app_id));
    std::string active_app;
    std::string error;
    if (!Display::get_instance().open_app(app_id, active_app, error, true)) {
        return service::FunctionResult{
            .success = false,
            .error_message = error,
        };
    }
    if (active_app != "emote") end_voice_after_page_reply();
    boost::json::object resp{
        {"ok", true},
        {"app_id", active_app},
        {"current_app", active_app},
    };
    return service::FunctionResult{
        .success = true,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult music_json(boost::json::object result)
{
    return {.success = true, .data = service::FunctionValue(boost::json::serialize(result))};
}

static watch_config::MusicApp selected_music_app(const std::string &app)
{
    using App = watch_config::MusicApp;
    if (app == "netease" || app == "网易云" || app == "网易云音乐") return App::Netease;
    if (app == "music" || app == "音乐") return App::Music;
    return watch_config::get().default_music_app;
}

static service::FunctionResult ask_music_app()
{
    return music_json({{"status", "choose_player"},
                       {"next_step", "请问用户将「音乐」还是「网易云」设为默认。用户选了才调用 Music.Preferences 保存，再重试原请求。"}});
}

static service::FunctionResult music_preferences_callback(service::FunctionParameterMap &&params)
{
    using App = watch_config::MusicApp;
    const auto name = to_lower_ascii(get_string_param(params, "app"));
    if (!name.empty()) {
        if (name != "music" && name != "netease" && name != "unset") return make_camera_error_result("播放器选项无效");
        const auto app = name == "unset" ? App::Unset : selected_music_app(name);
        if (!watch_config::update_and_save([app](watch_config::Config &cfg) { cfg.default_music_app = app; })) {
            return make_camera_error_result("无法保存默认播放器");
        }
    }
    return music_json({{"ok", true}, {"player", watch_config::music_app_label(watch_config::get().default_music_app)}});
}

static bool queue_terminal_voice_action(std::function<void()> action)
{
    ai_agents_invalidate_music_resume();
    {
        std::lock_guard lock(s_voice_music_mutex);
        s_voice_music = VoiceMusicRequest{};
        s_voice_music->terminal_action = std::move(action);
    }
    if (schedule_voice_handoff(10000)) return true;
    ai_agents_invalidate_music_resume();
    return false;
}

static bool queue_netease_voice(std::function<void(ScreenNetease &)> action)
{
    return queue_terminal_voice_action([action = std::move(action)]() mutable {
        if (!Display::get_instance().run_netease(std::move(action))) show_emote_system_hint("无法打开网易云");
    });
}

static inline std::mutex s_netease_results_mu;
static std::vector<ScreenNetease::OnlineSong> s_netease_results;
static std::string s_netease_results_owner;
static int64_t s_netease_results_generation = -1;

static service::FunctionResult show_mcp_music_search(const std::string &query, const std::string &source,
        bool local_miss = false, watch_config::MusicApp app = watch_config::MusicApp::Music)
{
    if (query.empty()) return make_camera_error_result("请输入歌名或歌手");
    if (app == watch_config::MusicApp::Netease && source != "local") {
        const auto binding = watch_cloud::CloudClient::get_instance().snapshot();
        std::string error;
        auto songs = ScreenNetease::query_catalog(query, error);
        if (!error.empty()) return make_camera_error_result(error);
        boost::json::array choices;
        for (const auto &song : songs) {
            choices.emplace_back(boost::json::object{{"track_id", "ne:" + std::to_string(song.id)},
                                                    {"title", song.title}, {"artist", song.artist}});
        }
        {
            std::lock_guard lock(s_netease_results_mu);
            s_netease_results = songs;
            s_netease_results_owner = binding.owner;
            s_netease_results_generation = binding.binding_generation;
        }
        if (!queue_netease_voice([q = query, songs = std::move(songs)](ScreenNetease &screen) mutable {
                screen.show_voice_search(std::move(q), std::move(songs));
            })) return make_camera_error_result("播放器忙，请重试");
        return music_json({{"ok", true}, {"candidates", std::move(choices)},
                           {"next_step", local_miss ? "告诉用户本地没有，已打开网易云结果。"
                                                    : "告诉用户已打开网易云搜索结果。"}});
    }
    show_emote_system_hint(local_miss ? "本地没有这首歌，正在搜索在线曲库" : "搜索音乐中");
    const auto sr = media::MusicSession::get_instance().search_sync(query, source);
    ESP_LOGI("VoCatMusic", "MCP search: %s (%u results)", sr.ok ? "ok" : "failed",
             static_cast<unsigned>(sr.candidates.size()));
    if (source == "online" || (!sr.candidates.empty() && sr.candidates.front().source == media::MusicSource::Online)) {
        ai_agents_invalidate_music_resume();
        {
            std::lock_guard lock(s_voice_music_mutex);
            s_voice_music = VoiceMusicRequest{
                .track_id = sr.candidates.empty() ? "" : sr.candidates.front().track_id,
                .query = query,
                .source = source,
                .open_search_result = true,
                .search_error = sr.error,
            };
        }
        end_voice_after_page_reply();
    }
    boost::json::array cands;
    for (const auto &c : sr.candidates) {
        cands.push_back(track_to_json(c));
    }
    boost::json::object resp{
        {"ok", sr.ok},
        {"request_id", static_cast<int64_t>(sr.request_id)},
        {"candidates", std::move(cands)},
        {"error", sr.error},
    };
    if (sr.ok && !sr.candidates.empty() && sr.candidates.front().source == media::MusicSource::Online) {
        resp["next_step"] = local_miss ? "本地没有这首歌，已在网上找到。询问用户在线播放还是下载。" :
                            "询问用户在线播放还是下载，等用户明确选择后再调用播放或下载工具。";
    }
    return service::FunctionResult{
        .success = sr.ok,
        .error_message = sr.ok ? std::string{} : sr.error,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult music_search_callback(service::FunctionParameterMap &&params)
{
    const std::string query = get_string_param(params, "query");
    if (s_voice_search_active.load(std::memory_order_acquire) && !query.empty()) {
        finish_voice_search_internal(0, query, "", true);
        return service::FunctionResult{
            .success = true,
            .data = service::FunctionValue(std::string("已按设备搜歌接口跳转至搜索结果页")),
        };
    }
    if (!s_last_voice_search_is_memo.load(std::memory_order_acquire) &&
        (esp_timer_get_time() - s_last_voice_search_finish_us.load(std::memory_order_acquire)) < 4000000LL &&
        Display::get_instance().current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music)) {
        return service::FunctionResult{
            .success = true,
            .data = service::FunctionValue(std::string("已按设备搜歌接口跳转至搜索结果页")),
        };
    }
    const auto source = to_lower_ascii(get_string_param(params, "source", "online"));
    const auto app = selected_music_app(to_lower_ascii(get_string_param(params, "app")));
    if (app == watch_config::MusicApp::Unset && source != "local") return ask_music_app();
    return show_mcp_music_search(query, source, false, app);
}

static boost::json::object local_music_page(const std::vector<media::TrackItem> &tracks, size_t offset)
{
    boost::json::array rows;
    const size_t end = std::min(offset + 12, tracks.size());
    for (size_t i = offset; i < end; ++i) {
        const auto &track = tracks[i];
        rows.emplace_back(boost::json::object{
            {"track_id", track.track_id}, {"title", track.title}, {"artist", track.artist}, {"source", track.source_label},
        });
    }
    boost::json::object page{{"count", tracks.size()}, {"tracks", std::move(rows)}};
    if (end < tracks.size()) page["next_offset"] = end;
    return page;
}

static service::FunctionResult music_list_callback(service::FunctionParameterMap &&params)
{
    auto &music = media::MusicSession::get_instance();
    const double requested = get_number_param(params, "offset");
    const size_t offset = requested > 0 && requested < 1024 ? static_cast<size_t>(requested) : 0;
    const auto tracks = offset ? music.cached_local_tracks() : music.scan_local_tracks();
    return service::FunctionResult{
        .success = true,
        .data = service::FunctionValue(boost::json::serialize(local_music_page(tracks, offset))),
    };
}

static std::vector<ScreenNetease::OnlineSong> remembered_netease_results()
{
    const auto binding = watch_cloud::CloudClient::get_instance().snapshot();
    std::lock_guard lock(s_netease_results_mu);
    if (!binding.bound || binding.owner != s_netease_results_owner ||
            binding.binding_generation != s_netease_results_generation) return {};
    return s_netease_results;
}

static const char *const kMusicConfirm = "已安排播放。只说“好，正在为你播放。”，设备会在播报后结束本轮对话。";

static int64_t identify_netease_download(const media::TrackItem &item)
{
    if (const auto id = media::netease_cache::download_song_id(item.url); id > 0) return id;
    std::string error;
    const auto candidates = ScreenNetease::query_catalog(item.title, error);
    const auto name = media::music_title_key(item.title);
    const auto artist = media::music_title_key(item.artist);
    const auto matches = [&](const ScreenNetease::OnlineSong &song) {
        return name == media::music_title_key(song.title) &&
               (artist.empty() || artist == media::music_title_key(song.artist));
    };
    const auto found = std::find_if(candidates.begin(), candidates.end(), matches);
    return found != candidates.end() && std::find_if(found + 1, candidates.end(), matches) == candidates.end()
         ? found->id : 0;
}

static std::vector<std::string> local_favorite_queue(const media::TrackItem &target)
{
    if (!target.url.starts_with("file://sdcard/music/netease/") ||
        !watch_cloud::CloudClient::get_instance().snapshot().connected) return {};
    const auto target_id = identify_netease_download(target);
    if (target_id <= 0) return {};
    std::vector<int64_t> ids{target_id};
    std::vector<std::string> tracks{target.track_id};
    for (const auto &track : media::MusicSession::get_instance().scan_netease_local_tracks(63)) {
        if (track.track_id == target.track_id) continue;
        const auto id = media::netease_cache::download_song_id(track.url);
        if (id <= 0 || std::find(ids.begin(), ids.end(), id) != ids.end()) continue;
        ids.push_back(id);
        tracks.push_back(track.track_id);
    }
    const auto ordered = ScreenNetease::order_local_favorites(ids);
    if (std::find(ordered.begin(), ordered.end(), target_id) == ordered.end()) return {};
    std::vector<std::string> queue;
    queue.reserve(ordered.size());
    for (const auto id : ordered) {
        const auto found = std::find(ids.begin(), ids.end(), id);
        if (found != ids.end()) queue.push_back(std::move(tracks[found - ids.begin()]));
    }
    return queue;
}

static service::FunctionResult play_netease_voice(const std::string &query, const std::string &id,
        bool favorites, const std::optional<media::TrackItem> &local)
{
    using Song = ScreenNetease::OnlineSong;
    std::string error;
    std::vector<Song> songs;
    Song chosen;
    int liked_offset = 0, liked_total = 0;
    if (local) {
        if (local->url.starts_with("file://sdcard/music/netease/") &&
            watch_cloud::CloudClient::get_instance().snapshot().connected) {
            const auto known_id = identify_netease_download(*local);
            if (known_id > 0) {
                songs = ScreenNetease::query_catalog({}, error, 0, known_id, &liked_offset, &liked_total);
                const auto found = std::find_if(songs.begin(), songs.end(), [known_id](const Song &song) {
                    return song.id == known_id;
                });
                if (found != songs.end()) {
                    chosen = *found;
                    favorites = true;
                }
            }
        }
        if (!chosen.id) {
            if (!queue_netease_voice([track = *local](ScreenNetease &screen) { screen.play_voice_local(track); })) {
                return make_camera_error_result("播放器忙，请重试");
            }
            return {.success = true, .data = service::FunctionValue(std::string(kMusicConfirm))};
        }
    } else if (favorites) {
        songs = ScreenNetease::query_catalog({}, error, 0, 0, &liked_offset, &liked_total);
        if (!error.empty()) return make_camera_error_result(error);
        if (songs.empty()) return make_camera_error_result("网易云「我喜欢」里还没有歌曲");
        chosen = songs.front();
    } else if (id.starts_with("ne:")) {
        songs = remembered_netease_results();
        const auto found = std::find_if(songs.begin(), songs.end(), [&](const Song &song) {
            return "ne:" + std::to_string(song.id) == id;
        });
        if (found == songs.end()) return make_camera_error_result("请先用网易云重新搜索这首歌");
        chosen = *found;
    } else if (!query.empty()) {
        songs = ScreenNetease::query_catalog(query, error);
        if (!error.empty()) return make_camera_error_result(error);
        const auto title = media::music_title_key(query);
        const auto exact = [&](const Song &song) {
            return title == media::music_title_key(song.title) ||
                   title == media::music_title_key(song.artist + song.title);
        };
        const auto match = std::find_if(songs.begin(), songs.end(), exact);
        if (match == songs.end() || std::find_if(match + 1, songs.end(), exact) != songs.end()) {
            return show_mcp_music_search(query, "online", true, watch_config::MusicApp::Netease);
        }
        chosen = *match;
    } else {
        if (!queue_netease_voice([](ScreenNetease &screen) { screen.resume_voice_player(); })) {
            return make_camera_error_result("播放器忙，请重试");
        }
        return {.success = true, .data = service::FunctionValue(std::string(kMusicConfirm))};
    }
    if (!queue_netease_voice([song = std::move(chosen), queue = std::move(songs), favorites, liked_offset, liked_total,
                             url = local ? local->url : std::string{}](ScreenNetease &screen) mutable {
            screen.play_voice_online(std::move(song), std::move(queue), favorites, std::move(url),
                                     liked_offset, liked_total);
        })) return make_camera_error_result("播放器忙，请重试");
    return {.success = true, .data = service::FunctionValue(std::string(kMusicConfirm))};
}

static service::FunctionResult music_play_callback(service::FunctionParameterMap &&params)
{
    VoiceMusicRequest request{
        .track_id = get_string_param(params, "track_id"),
        .query = get_string_param(params, "query"),
        .source = to_lower_ascii(get_string_param(params, "source", "auto")),
        .search_error = {},
    };
    if (s_voice_search_active.load(std::memory_order_acquire) && !request.query.empty()) {
        finish_voice_search_internal(0, request.query, "", true);
        return service::FunctionResult{
            .success = true,
            .data = service::FunctionValue(std::string("已按设备搜歌接口跳转至搜索结果页")),
        };
    }
    auto &music = media::MusicSession::get_instance();
    const bool favorites = get_string_param(params, "library") == "liked" ||
                           request.query == "我喜欢的音乐" || request.query == "我喜欢";
    const auto app = favorites || request.track_id.starts_with("ne:") ? watch_config::MusicApp::Netease :
                     selected_music_app(to_lower_ascii(get_string_param(params, "app")));
    if (app == watch_config::MusicApp::Unset) return ask_music_app();
    if (favorites || request.track_id.starts_with("ne:")) return play_netease_voice({}, request.track_id, favorites, {});
    if (!request.track_id.empty() && !music.find_track_by_id(request.track_id)) {
        music.scan_local_tracks();
        if (!music.find_track_by_id(request.track_id)) {
            if (request.query.empty()) return make_camera_error_result("该曲目编号已失效，请按歌名重新搜索");
            request.track_id.clear();
        }
    }
    if (request.track_id.empty() && !request.query.empty() && request.source != "online") {
        const auto local = music.search_sync(request.query, "local");
        if (local.candidates.empty()) {
            const auto tracks = music.cached_local_tracks();
            if (tracks.empty()) {
                if (request.source == "local") return make_camera_error_result(local.error);
                return show_mcp_music_search(request.query, "online", true, app);
            }
            auto review = local_music_page(tracks, 0);
            review["status"] = "review_local";
            review["query"] = request.query;
            review["next_step"] = request.source == "local"
                ? "检查曲库歌名、歌手、谐音和简称。明确唯一则再次调用 Music.Play 并传 track_id，多个合理则询问，确无匹配则说明本地未找到。"
                : "先检查曲库歌名、歌手、谐音和简称。明确唯一则再次调用 Music.Play 并传 track_id，多个合理则询问。确无匹配就告诉用户本地未找到，并立即调用 Music.Search(source=online) 搜索原关键词。";
            return {.success = true, .data = service::FunctionValue(boost::json::serialize(review))};
        }
        const auto &first = local.candidates.front();
        if (!local.unique_local_match) {
            boost::json::array choices;
            for (const auto &track : local.candidates) choices.emplace_back(track_to_json(track));
            return {.success = true, .data = service::FunctionValue(boost::json::serialize(
                     boost::json::object{{"ok", true}, {"status", "choose"}, {"candidates", std::move(choices)},
                                         {"next_step", "请确认曲目，得到确认后用对应 track_id 调用 Music.Play。"}}))};
        }
        request.track_id = first.track_id;
    }
    if (app == watch_config::MusicApp::Netease) {
        const auto local = music.find_track_by_id(request.track_id);
        return play_netease_voice(request.query, request.track_id, false,
                                  local && local->source == media::MusicSource::Local ? local : std::nullopt);
    }
    if (request.track_id.empty() && !request.query.empty() && request.source == "online" && !music.has_online_api_key()) {
        return make_camera_error_result("请在 VoCat 控制台的设备设置中配置在线音乐密钥");
    }
    if (const auto local = music.find_track_by_id(request.track_id); local && local->source == media::MusicSource::Local) {
        request.local_queue = local_favorite_queue(*local);
    }
    ai_agents_invalidate_music_resume();
    {
        std::lock_guard lock(s_voice_music_mutex);
        s_voice_music = std::move(request);
    }
    if (!schedule_voice_handoff(10000)) {
        ai_agents_invalidate_music_resume();
        return make_camera_error_result("播放器忙，请重试");
    }
    return {.success = true, .data = service::FunctionValue(
             std::string(kMusicConfirm))};
}

static service::FunctionResult music_control_callback(service::FunctionParameterMap &&params)
{
    const std::string action = get_string_param(params, "action");
    const std::string low_act = to_lower_ascii(action);
    if (low_act == "play") return music_play_callback({});
    if (low_act == "resume") {
        const auto state = media::MusicSession::get_instance().snapshot(false).state;
        if (state == media::PlayStatus::Idle) return music_play_callback({});
        if (state == media::PlayStatus::Paused) {
            if (!queue_terminal_voice_action([] { media::MusicSession::get_instance().control("resume"); })) {
                return make_camera_error_result("播放器忙，请重试");
            }
            return {.success = true, .data = service::FunctionValue(std::string(kMusicConfirm))};
        }
    }
    if (low_act == "seek") {
        const double pos = get_number_param(params, "position_seconds", -1);
        const auto current = media::MusicSession::get_instance().snapshot(true);
        if (!std::isfinite(pos) || pos < 0 || !current.duration_ms || pos * 1000 > current.duration_ms ||
                !current.play_url.starts_with("file://")) return make_camera_error_result("该位置或音源无法调整进度");
        if (!GeneralServices::seek_playback(static_cast<uint32_t>(pos * 1000), current.duration_ms)) {
            return make_camera_error_result("未提交进度调整");
        }
        return {.success = true, .data = service::FunctionValue(std::string("已提交进度调整"))};
    }
    if (low_act == "pause") show_emote_system_hint("已暂停播放");
    else if (low_act == "stop") show_emote_system_hint("已停止播放");
    else if (low_act == "next") show_emote_system_hint("切换下一首");
    else if (low_act == "prev" || low_act == "previous") show_emote_system_hint("切换上一首");
    else show_emote_system_hint("控制播放中");

    const auto res = media::MusicSession::get_instance().control(action);
    boost::json::object resp = snapshot_to_json(res.snapshot);
    resp["ok"] = res.ok;
    resp["action"] = action;
    resp["status"] = res.status;
    if (!res.error.empty()) {
        resp["error"] = res.error;
    }
    return service::FunctionResult{
        .success = res.ok,
        .error_message = res.ok ? std::string{} : res.error,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult music_status_callback(service::FunctionParameterMap &&params)
{
    (void)params;
    const auto snap = media::MusicSession::get_instance().snapshot(true);
    return service::FunctionResult{
        .success = true,
        .data = service::FunctionValue(boost::json::serialize(snapshot_to_json(snap))),
    };
}

static service::FunctionResult music_download_callback(service::FunctionParameterMap &&params)
{
    std::string track_id = get_string_param(params, "track_id");
    const auto query = get_string_param(params, "query");
    const auto app = track_id.starts_with("ne:") ? watch_config::MusicApp::Netease :
                     selected_music_app(to_lower_ascii(get_string_param(params, "app")));
    if (app == watch_config::MusicApp::Unset) return ask_music_app();
    if (app == watch_config::MusicApp::Netease) {
        auto songs = remembered_netease_results();
        std::string error;
        if (track_id.empty() && !query.empty()) songs = ScreenNetease::query_catalog(query, error);
        if (!error.empty()) return make_camera_error_result(error);
        const auto title = media::music_title_key(query);
        const auto snapshot = media::MusicSession::get_instance().snapshot(false);
        auto matches = [&](const ScreenNetease::OnlineSong &s) {
            if (!track_id.empty()) return "ne:" + std::to_string(s.id) == track_id;
            if (!title.empty()) return media::music_title_key(s.title) == title;
            return s.id == snapshot.netease_song_id;
        };
        const auto found = std::find_if(songs.begin(), songs.end(), matches);
        if (found == songs.end() || std::find_if(found + 1, songs.end(), matches) != songs.end()) {
            if (track_id.empty() && title.empty() && snapshot.netease_song_id > 0) {
                songs = {{.id = snapshot.netease_song_id, .title = snapshot.title, .artist = snapshot.artist, .album = snapshot.album}};
                const auto song = songs.front();
                if (!queue_netease_voice([song](ScreenNetease &screen) { screen.download_voice_song(song); })) {
                    return make_camera_error_result("下载任务繁忙，请重试");
                }
                return music_json({{"ok", true}, {"status", "queued"}});
            }
            return make_camera_error_result("请先用网易云搜索并选择要下载的歌曲");
        }
        if (!queue_netease_voice([song = *found](ScreenNetease &screen) { screen.download_voice_song(song); })) {
            return make_camera_error_result("下载任务繁忙，请重试");
        }
        return music_json({{"ok", true}, {"status", "queued"}});
    }
    auto &music = media::MusicSession::get_instance();
    if (track_id.empty() && !query.empty()) {
        const auto search = music.search_sync(query, "online");
        if (!search.ok || search.candidates.empty()) return make_camera_error_result(search.error);
        const auto title = media::music_title_key(query);
        const auto matches = [&](const media::TrackItem &song) {
            return title == media::music_title_key(song.title) ||
                   title == media::music_title_key(song.artist + song.title);
        };
        const auto found = std::find_if(search.candidates.begin(), search.candidates.end(), matches);
        if (found == search.candidates.end() || std::find_if(found + 1, search.candidates.end(), matches) != search.candidates.end()) {
            return make_camera_error_result("请先搜索并确认要下载的歌曲");
        }
        track_id = found->track_id;
    }
    show_emote_system_hint("下载音乐中");
    const auto job = music.download_track(track_id);
    boost::json::object resp{
        {"ok", job.ok},
        {"request_id", static_cast<int64_t>(job.request_id)},
        {"status", job.status},
        {"track_id", job.track_id},
        {"title", job.title},
        {"path", job.path},
        {"percent", job.percent},
        {"speed_kbps", job.speed_kbps},
        {"message", job.message},
    };
    return service::FunctionResult{
        .success = job.ok,
        .error_message = job.ok ? std::string{} : job.message,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult music_job_status_callback(service::FunctionParameterMap &&params)
{
    const double req = get_number_param(params, "request_id", 0.0);
    const uint32_t req_id = req > 0.0 ? static_cast<uint32_t>(req) : 0U;
    const auto job = media::MusicSession::get_instance().job_status(req_id);
    boost::json::object resp{
        {"ok", job.ok},
        {"request_id", static_cast<int64_t>(job.request_id)},
        {"status", job.status},
        {"track_id", job.track_id},
        {"title", job.title},
        {"path", job.path},
        {"percent", job.percent},
        {"speed_kbps", job.speed_kbps},
        {"message", job.message},
    };
    return service::FunctionResult{
        .success = job.ok,
        .error_message = job.ok ? std::string{} : job.message,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult alarm_set_callback(service::FunctionParameterMap &&params)
{
    auto &manager = watch_alarm::AlarmManager::get_instance();
    const auto requested_id = get_number_param(params, "id", 0);
    if (!std::isfinite(requested_id) || requested_id < 0 || requested_id > UINT8_MAX ||
            std::trunc(requested_id) != requested_id) return make_camera_error_result("闹钟编号无效");
    watch_alarm::AlarmItem item{};
    if (requested_id > 0) {
        const auto alarms = manager.list_alarms();
        const auto old = std::find_if(alarms.begin(), alarms.end(), [&](const auto &a) { return a.id == requested_id; });
        if (old == alarms.end()) return make_camera_error_result("找不到要修改的闹钟");
        item = *old;
    }
    const double hour = get_number_param(params, "hour", -1);
    const double minute = get_number_param(params, "minute", -1);
    if ((hour != -1 && (!std::isfinite(hour) || hour < 0 || hour > 23 || std::trunc(hour) != hour)) ||
            (minute != -1 && (!std::isfinite(minute) || minute < 0 || minute > 59 || std::trunc(minute) != minute)) ||
            (!item.id && (hour == -1 || minute == -1))) return make_camera_error_result("请提供有效的闹钟小时和分钟");
    if (hour >= 0) item.hour = static_cast<uint8_t>(hour);
    if (minute >= 0) item.minute = static_cast<uint8_t>(minute);
    const auto repeat = to_lower_ascii(get_string_param(params, "repeat"));
    const auto label = get_string_param(params, "label");
    if (!label.empty()) item.label = label;
    if (repeat == "daily" || repeat == "everyday" || repeat == "每天") {
        item.repeat_mask = 0x7F;
    } else if (repeat == "weekday" || repeat == "weekdays" || repeat == "工作日") {
        item.repeat_mask = 0x3E;
    } else if (repeat == "weekend" || repeat == "weekends" || repeat == "周末") {
        item.repeat_mask = 0x41;
    } else if (repeat == "once" || repeat == "一次") {
        item.repeat_mask = 0x00;
    } else if (!repeat.empty()) {
        return make_camera_error_result("请选择单次、每天、工作日或周末");
    }

    const uint8_t id = manager.upsert_alarm(item);
    if (id == 0) {
        return service::FunctionResult{
            .success = false,
            .error_message = "无法保存闹钟，请检查数量或稍后重试",
        };
    }
    boost::json::object resp{
        {"ok", true},
        {"id", static_cast<int64_t>(id)},
        {"hour", item.hour},
        {"minute", item.minute},
        {"repeat", watch_alarm::format_repeat_mask(item.repeat_mask)},
        {"label", item.label},
    };
    return service::FunctionResult{
        .success = true,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult alarm_list_callback(service::FunctionParameterMap &&params)
{
    (void)params;
    show_emote_system_hint("正在查看闹钟...");
    const auto alarms = watch_alarm::AlarmManager::get_instance().list_alarms();
    boost::json::array arr;
    for (const auto &a : alarms) {
        arr.push_back(boost::json::object{
            {"id", static_cast<int64_t>(a.id)},
            {"hour", static_cast<int64_t>(a.hour)},
            {"minute", static_cast<int64_t>(a.minute)},
            {"repeat", watch_alarm::format_repeat_mask(a.repeat_mask)},
            {"enabled", a.enabled},
            {"label", a.label},
        });
    }
    boost::json::object resp{{"ok", true}, {"alarms", std::move(arr)}};
    return service::FunctionResult{
        .success = true,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult alarm_delete_callback(service::FunctionParameterMap &&params)
{
    const auto raw_id = get_number_param(params, "id", 0.0);
    if (!std::isfinite(raw_id) || raw_id < 1 || raw_id > UINT8_MAX ||
            std::trunc(raw_id) != raw_id) return make_camera_error_result("闹钟编号无效");
    const auto id = static_cast<uint8_t>(raw_id);
    show_emote_system_hint("正在删除闹钟...");
    const bool ok = watch_alarm::AlarmManager::get_instance().remove_alarm(id);
    boost::json::object resp{{"ok", ok}, {"id", static_cast<int64_t>(id)}};
    return service::FunctionResult{
        .success = ok,
        .error_message = ok ? std::string{} : "未找到指定ID的闹钟",
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult weather_query_callback(service::FunctionParameterMap &&params)
{
    (void)params;
    show_emote_system_hint("正在查询天气...");
    auto &ws = watch_weather::WeatherService::get_instance();
    auto snap = ws.snapshot();
    if (!watch_config::has_caiyun_token() && !snap.valid) {
        return make_camera_error_result("请在 VoCat 控制台的天气设置中配置彩云天气密钥");
    }
    if (!snap.valid) {
        ws.fetch_now_sync();
        snap = ws.snapshot();
    }
    boost::json::array forecast;
    for (const auto &day : snap.daily) {
        forecast.emplace_back(boost::json::object{{"day", day.date_label}, {"min", day.min_temp},
                              {"max", day.max_temp}, {"weather", watch_weather::skycon_to_cn(day.skycon)}});
    }
    boost::json::object resp{
        {"ok", snap.valid}, {"forecast", std::move(forecast)},
        {"key_configured", watch_config::has_caiyun_token()},
        {"age_seconds", snap.updated_us > 0 ? (esp_timer_get_time() - snap.updated_us) / 1000000 : -1},
        {"city", snap.city_name},
        {"temperature", snap.temp},
        {"min_temp", snap.min_temp},
        {"max_temp", snap.max_temp},
        {"skycon", snap.skycon_cn},
        {"humidity_pct", snap.humidity_pct},
        {"aqi", snap.aqi_chn},
        {"aqi_desc", snap.aqi_desc},
        {"wind", snap.wind_dir_cn + std::to_string(snap.wind_level) + "级"},
        {"ultraviolet", snap.uv_desc},
        {"dressing", snap.dressing.desc},
        {"error", snap.error},
    };
    return service::FunctionResult{
        .success = snap.valid,
        .error_message = snap.valid ? std::string{} : snap.error,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult mcp_object(boost::json::object data)
{
    return {.success = true, .data = service::FunctionValue(boost::json::serialize(data))};
}

static service::FunctionResult device_status_callback(service::FunctionParameterMap &&)
{
    const auto cloud = watch_cloud::CloudClient::get_instance().snapshot();
    const auto batt = battery::get();
    const auto &audio = GeneralServices::get_instance();
    const auto brightness = DisplayHelper::call_function_sync<double>(
        DisplayHelper::FunctionId::GetBacklightBrightness, double(Display::get_instance().output_id()));
    wifi_ap_record_t ap{};
    const bool wifi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    return mcp_object({
        {"ok", true}, {"version", watch_config::firmware_version()},
        {"wifi_online", wifi}, {"cloud_online", cloud.connected}, {"cloud_bound", cloud.bound},
        {"cloud_unbind_pending", cloud.unbind_pending}, {"xiaozhi_state", cloud.xiaozhi_state},
        {"ota_channel", cloud.ota_channel}, {"ota_latest", cloud.latest_version}, {"ota_progress", cloud.ota_progress},
        {"sd_available", storage::sd_ready()}, {"storage_free_kib", storage::free_kb()},
        {"storage_total_kib", storage::total_kb()}, {"battery_percent", batt.percent}, {"charging", batt.charging},
        {"volume", audio.user_volume(-1)}, {"muted", audio.is_muted()}, {"brightness", brightness.value_or(-1)},
        {"music_key_configured", watch_config::has_music_api_key()},
        {"weather_key_configured", watch_config::has_caiyun_token()},
    });
}

static service::FunctionResult device_control_callback(service::FunctionParameterMap &&params)
{
    const std::string action = get_string_param(params, "action");
    const double requested = get_number_param(params, "value", -101);
    if (action == "check_update") {
        watch_cloud::CloudClient::get_instance().check_ota_async();
        return mcp_object({{"ok", true}, {"state", "checking"}});
    }
    if (action == "bluetooth" || action == "bluetooth_status") {
        if (action == "bluetooth") {
            if (requested != 0 && requested != 1) return make_camera_error_result("蓝牙开关值必须是 0 或 1");
            const auto changed = BtSpeakerHelper::call_function_sync(
                requested == 1 ? BtSpeakerHelper::FunctionId::Start : BtSpeakerHelper::FunctionId::Stop);
            if (!changed) return make_camera_error_result("蓝牙开关失败");
            const bool en = (requested == 1);
            watch_config::update_and_save([en](watch_config::Config &c) { c.bt_enabled = en; });
        }
        const auto state = BtSpeakerHelper::call_function_sync<boost::json::object>(BtSpeakerHelper::FunctionId::GetState);
        if (!state) return make_camera_error_result("蓝牙状态不可用");
        BtSpeakerHelper::State device{};
        if (!BROOKESIA_DESCRIBE_FROM_JSON(state.value(), device)) return make_camera_error_result("蓝牙状态无效");
        return mcp_object({{"ok", true}, {"started", device.is_started}, {"connected", device.is_connected},
                           {"playing", device.is_music_active}});
    }
    if (!std::isfinite(requested) || requested < -100 || requested > 100 || std::trunc(requested) != requested) {
        return make_camera_error_result("设定值超出范围");
    }
    auto &audio = GeneralServices::get_instance();
    const int value = static_cast<int>(requested);
    if (action == "mute" && (value == 0 || value == 1)) {
        audio.set_muted(value != 0);
        return mcp_object({{"ok", true}, {"muted", audio.is_muted()}});
    }
    if (action == "volume" || action == "volume_delta") {
        if (action == "volume" && value < 0) return make_camera_error_result("音量范围是 0 到 100");
        const auto volume = action == "volume" ? value : std::clamp(audio.user_volume(30) + value, 0, 100);
        audio.set_user_volume(volume);
        return mcp_object({{"ok", true}, {"volume", audio.user_volume(volume)}});
    }
    if (action == "brightness" || action == "brightness_delta") {
        if (action == "brightness" && value < 10) return make_camera_error_result("亮度范围是 10 到 100");
        const double output = Display::get_instance().output_id();
        const auto before = DisplayHelper::call_function_sync<double>(DisplayHelper::FunctionId::GetBacklightBrightness, output);
        if (action == "brightness_delta" && !before) return make_camera_error_result("无法读取当前亮度");
        const double brightness = action == "brightness" ? double(value) : std::clamp(before.value() + value, 10.0, 100.0);
        if (!DisplayHelper::call_function_sync(DisplayHelper::FunctionId::SetBacklightBrightness, output, brightness)) {
            return make_camera_error_result("亮度调整失败");
        }
        return mcp_object({{"ok", true}, {"brightness", brightness}});
    }
    return make_camera_error_result("不支持的设备操作");
}

static service::FunctionResult alarm_control_callback(service::FunctionParameterMap &&params)
{
    auto &manager = watch_alarm::AlarmManager::get_instance();
    const auto action = get_string_param(params, "action");
    if (action == "dismiss" || action == "snooze") {
        if (!manager.is_ringing()) return make_camera_error_result("当前没有响铃的闹钟");
        if (!(action == "dismiss" ? manager.dismiss_ringing() : manager.snooze_ringing())) {
            return make_camera_error_result("闹钟状态更新失败");
        }
        return mcp_object({{"ok", true}, {"action", action}});
    }
    const double requested_id = get_number_param(params, "id", 0);
    if (!std::isfinite(requested_id) || requested_id < 1 || requested_id > UINT8_MAX ||
            std::trunc(requested_id) != requested_id) return make_camera_error_result("请先查询具体闹钟编号");
    if (action != "enable" && action != "disable") return make_camera_error_result("不支持的闹钟操作");
    if (!manager.set_enabled(static_cast<uint8_t>(requested_id), action == "enable")) {
        return make_camera_error_result("找不到该闹钟");
    }
    return mcp_object({{"ok", true}, {"id", requested_id}, {"enabled", action == "enable"}});
}

static service::FunctionResult weather_city_callback(service::FunctionParameterMap &&params)
{
    auto &weather = watch_weather::WeatherService::get_instance();
    const auto cities = weather.cities();
    const auto city_name = get_string_param(params, "city");
    const auto action = get_string_param(params, "action", "select");
    if (!city_name.empty()) {
        const auto match = std::find_if(cities.begin(), cities.end(), [&](const auto &city) { return city.name == city_name; });
        if (action == "add" && match == cities.end()) {
            const auto lon = get_number_param(params, "longitude", 181);
            const auto lat = get_number_param(params, "latitude", 91);
            if (!std::isfinite(lon) || !std::isfinite(lat) || std::abs(lon) > 180 || std::abs(lat) > 90) {
                return make_camera_error_result("请在控制台按地名添加，或明确提供该城市的经纬度");
            }
            if (!weather.add_city(city_name, lon, lat, true)) return make_camera_error_result("无法添加城市，请检查列表容量");
        } else {
            if (match == cities.end()) return make_camera_error_result("这座城市还未添加，请在 VoCat 控制台按地名添加");
            const int index = static_cast<int>(match - cities.begin());
            if (action == "remove") {
                if (!weather.remove_city(index)) return make_camera_error_result("无法删除该城市");
            } else if ((action == "select" || action == "add") && !weather.select_city(index)) {
                return make_camera_error_result("切换城市失败");
            }
        }
    }
    boost::json::array names;
    for (const auto &city : weather.cities()) names.emplace_back(city.name);
    return mcp_object({{"ok", true}, {"cities", std::move(names)}, {"active_index", weather.active_city_index()}});
}

static service::FunctionResult memo_add_callback(service::FunctionParameterMap &&params)
{
    const std::string text = get_string_param(params, "text");
    if (text.empty()) return make_camera_error_result("请提供便签内容");
    const uint16_t id = watch_memo::MemoManager::get_instance().add(text);
    if (id == 0) return make_camera_error_result("保存便签失败，请稍后重试");
    show_emote_system_hint("已记便签: " + text);
    return mcp_object({{"ok", true}, {"id", static_cast<int64_t>(id)}, {"text", text}});
}

static service::FunctionResult memo_list_callback(service::FunctionParameterMap &&)
{
    const auto memos = watch_memo::MemoManager::get_instance().list();
    boost::json::array arr;
    for (const auto &m : memos) {
        arr.push_back(boost::json::object{
            {"id", static_cast<int64_t>(m.id)},
            {"text", m.text},
            {"done", m.done},
        });
    }
    return mcp_object({{"ok", true}, {"count", static_cast<int64_t>(arr.size())}, {"memos", std::move(arr)}});
}

static service::FunctionResult memo_done_callback(service::FunctionParameterMap &&params)
{
    const double raw_id = get_number_param(params, "id", 0.0);
    const double raw_done = get_number_param(params, "done", 1.0);
    if (!std::isfinite(raw_id) || raw_id < 1 || raw_id > 65535 || std::trunc(raw_id) != raw_id) {
        return make_camera_error_result("请先用 Memo.List 查便签编号");
    }
    const bool ok = watch_memo::MemoManager::get_instance().set_done(static_cast<uint16_t>(raw_id), raw_done != 0.0);
    if (!ok) return make_camera_error_result("未找到该便签");
    return mcp_object({{"ok", true}, {"id", static_cast<int64_t>(raw_id)}, {"done", raw_done != 0.0}});
}

static service::FunctionResult memo_delete_callback(service::FunctionParameterMap &&params)
{
    const double raw_id = get_number_param(params, "id", 0.0);
    if (!std::isfinite(raw_id) || raw_id < 1 || raw_id > 65535 || std::trunc(raw_id) != raw_id) {
        return make_camera_error_result("请先用 Memo.List 查便签编号");
    }
    const bool ok = watch_memo::MemoManager::get_instance().remove(static_cast<uint16_t>(raw_id));
    if (!ok) return make_camera_error_result("未找到该便签");
    return mcp_object({{"ok", true}, {"id", static_cast<int64_t>(raw_id)}});
}

static service::FunctionResult timer_callback(service::FunctionParameterMap &&params)
{
    const auto action = get_string_param(params, "action");
    auto &display = Display::get_instance();
    if (action == "status") {
        const auto state = display.timer_snapshot();
        const char *mode = state.is_pomodoro ? (state.is_break ? "pomodoro_break" : "pomodoro_focus")
                           : (state.is_countdown ? "countdown" : "stopwatch");
        return mcp_object({{"ok", true}, {"mode", mode}, {"is_pomodoro", state.is_pomodoro},
                           {"is_break", state.is_break}, {"round", static_cast<int64_t>(state.round)},
                           {"running", state.running}, {"finished", state.finished},
                           {"remaining_ms", state.remaining_ms}, {"target_ms", state.target_ms}});
    }
    if (action != "start" && action != "pomodoro" && action != "pomodoro_break" &&
            action != "pause" && action != "resume" && action != "reset") {
        return make_camera_error_result("不支持的计时操作");
    }
    const auto seconds = get_number_param(params, "seconds", 0);
    if (!std::isfinite(seconds) || seconds < 0 || seconds > 86400 ||
            (action == "start" && seconds < 1)) return make_camera_error_result("倒计时范围为 1 秒至 24 小时");
    if (!display.control_timer(action, static_cast<uint32_t>(seconds))) return make_camera_error_result("计时器暂不可用");
    if (action == "start" || action == "pomodoro" || action == "pomodoro_break") end_voice_after_page_reply();
    return mcp_object({{"ok", true}, {"state", "queued"}});
}

static bool add_watch_mcp_tools()
{
    static std::atomic<bool> s_registered{false};
    if (s_registered.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }

    std::vector<mcp_utils::CustomTool> tools;
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "App.Open",
            .description = "打开应用：普通音乐 music，网易云 netease，电子木鱼 woodfish，便签 memo，计时 timer，相册 album，设置 settings，其他 emote, launcher, control_center, notifications, minus_one, alarm, weather, files, game, wifi, about。拍照用 Camera.TakePhoto。",
            .parameters = {
                {
                    .name = "app_id",
                    .description = "Target app identifier.",
                    .type = service::FunctionValueType::String,
                },
            },
            .require_scheduler = false,
        },
        .callback = app_open_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.Search",
            .description = "【必须使用本设备接口搜歌，严禁使用小智内置/平台自带搜歌】当用户搜歌、找歌，或在手表搜歌页只说歌名/歌手名或说“我想听XX/搜XX”时，必须从原话中判断并提取歌名关键词作为 query 调用本工具。仅打开搜索结果页，不自动播放。",
            .parameters = {
                {.name = "app", .description = "只有用户明确指定时用 netease 或 music，未指定留空。", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {
                    .name = "query",
                    .description = "Extracted song title or artist + song title keyword (e.g. 晴天, 周杰伦 稻香).",
                    .type = service::FunctionValueType::String,
                },
                {
                    .name = "source",
                    .description = "Search source: online (default), local, or auto.",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string("online")),
                },
            },
            .require_scheduler = false,
        },
        .callback = music_search_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.List",
            .description = "查看手表本地SD卡曲库里有哪些已保存的歌曲及编号。在回答“本地有没有某首歌”前必须先调用本工具或 Music.Play，严禁凭空说没有这首歌。",
            .parameters = {{
                .name = "offset", .description = "下一页使用上次返回的 next_offset。",
                .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(0.0),
            }},
            .require_scheduler = false,
        },
        .callback = music_list_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.Play",
            .description = "点歌默认先匹配 SD 卡。收到 choose_player 就询问默认播放器。收到 review_local 先看曲库和 Music.List，用唯一实际 track_id；有歧义请确认；确认本地没有才告知并调用 Music.Search(source=online)，保留指定 app。播放我喜欢用 library=liked。",
            .parameters = {
                {.name = "app", .description = "用户明确指定时用 netease 或 music，未指定留空。", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {.name = "library", .description = "用户要播放网易云「我喜欢」时传 liked，其余留空。", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {
                    .name = "track_id",
                    .description = "Use the returned track_id when you have selected a specific song from the device library or search results. Never invent an ID.",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string("")),
                },
                {
                    .name = "query",
                    .description = "Use the title as spoken, or the exact title/track_id returned by Music.List. For example, 5点20AM and 5:20AM match the same local title.",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string("")),
                },
                {
                    .name = "source",
                    .description = "auto 优先 SD；明确只听本地用 local，明确只在线用 online。",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string("auto")),
                },
            },
            .require_scheduler = false,
        },
        .callback = music_play_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.Control",
            .description = "控制音乐暂停、继续、停止、切歌和进度。本机曲目支持 seek。",
            .parameters = {
                {
                    .name = "action",
                    .description = "pause, resume, stop, next, previous, seek.",
                    .type = service::FunctionValueType::String,
                },
                {.name = "position_seconds", .description = "Target seconds for seek.",
                 .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(-1.0)},
            },
            .require_scheduler = false,
        },
        .callback = music_control_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.Status",
            .description = "Get current music playback source, state, title, progress, buffering percent, and download status.",
            .require_scheduler = false,
        },
        .callback = music_status_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.Download",
            .description = "仅在用户明确选择下载后，将在线歌曲保存到 SD 卡。track_id 留空时使用最近的在线歌曲。",
            .parameters = {
                {.name = "app", .description = "用户明确指定时用 netease 或 music。", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {.name = "query", .description = "没有 track_id 时可传完整歌名。", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {
                    .name = "track_id",
                    .description = "Track ID from Music.Search (empty for current online song).",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string("")),
                },
            },
            .require_scheduler = false,
        },
        .callback = music_download_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.JobStatus",
            .description = "Query background music download job status by request_id (0 for current job).",
            .parameters = {
                {
                    .name = "request_id",
                    .description = "Download request ID returned by Music.Download.",
                    .type = service::FunctionValueType::Number,
                    .default_value = service::FunctionValue(0.0),
                },
            },
            .require_scheduler = false,
        },
        .callback = music_job_status_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Alarm.Set",
            .description = "新建或修改定时闹钟。只要用户说了具体提醒时间（如“明早8点提醒我吃药”“记得下午3点叫我开会”），必须调用本工具并把提醒内容填入 label；若没有具体提醒时间只是随手记事，请改用 Memo.Add。修改时先用 Alarm.List 查编号。",
            .parameters = {
                {.name = "id", .description = "ID to edit. Omit to create.", .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(0.0)},
                {.name = "hour", .description = "Hour in 24h format (0-23).", .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(-1.0)},
                {.name = "minute", .description = "Minute (0-59).", .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(-1.0)},
                {.name = "repeat", .description = "once, daily, weekday or weekend.", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {.name = "label", .description = "提醒事项或闹钟内容（如“开会”“吃药”“取快递”），用户说了提醒什么就必须填写。", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
            },
            .require_scheduler = false,
        },
        .callback = alarm_set_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Alarm.List",
            .description = "List all configured watch alarms with their id, time, repeat schedule, and enabled status.",
            .require_scheduler = false,
        },
        .callback = alarm_list_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Alarm.Delete",
            .description = "Delete a watch alarm by its numeric id.",
            .parameters = {
                {.name = "id", .description = "Alarm ID returned by Alarm.List or Alarm.Set.", .type = service::FunctionValueType::Number},
            },
            .require_scheduler = false,
        },
        .callback = alarm_delete_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Weather.Query",
            .description = "Query live Caiyun weather for the watch's currently selected city (temperature, skycon, min/max, AQI, wind, humidity, UV, dressing).",
            .require_scheduler = false,
        },
        .callback = weather_query_callback,
    });


    const auto add = [&](const char *name, const char *description,
                         std::vector<service::FunctionParameterSchema> parameters, auto callback) {
        tools.push_back({
            .schema = {.name = name, .description = description,
                       .parameters = std::move(parameters), .require_scheduler = false},
            .callback = callback,
        });
    };
    add("Device.Status", "查设备电量、存储、Wi-Fi、亮度、音量、固件、OTA、小智及 VoCat 云端绑定状态。", {},
        device_status_callback);
    add("Device.Control", "调音量、亮度、静音、蓝牙，或检查更新。需要改动时才调用。",
        {
            {.name = "action", .description = "volume, volume_delta, brightness, brightness_delta, mute, bluetooth, bluetooth_status, check_update.",
             .type = service::FunctionValueType::String},
            {.name = "value", .description = "Percent or signed change. For mute/bluetooth: 1 on, 0 off.",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(-101.0)},
        }, device_control_callback);
    add("Alarm.Control", "启停指定闹钟，或关闭正在响的闹钟、稍后再响。先用 Alarm.List 查指定编号。",
        {
            {.name = "action", .description = "enable, disable, dismiss, snooze.", .type = service::FunctionValueType::String},
            {.name = "id", .description = "Required for enable or disable.", .type = service::FunctionValueType::Number,
             .default_value = service::FunctionValue(0.0)},
        }, alarm_control_callback);
    add("Weather.City", "查城市列表，或按完整地名切换、删除；经纬度明确时可添加。",
        {
            {.name = "city", .description = "Exact city name. Omit to list.",
             .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
            {.name = "action", .description = "select, add or remove.",
             .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string("select"))},
            {.name = "longitude", .description = "User-provided longitude for add.",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(181.0)},
            {.name = "latitude", .description = "User-provided latitude for add.",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(91.0)},
        },
        weather_city_callback);
    add("Timer.Control", "控制倒计时与番茄钟（开始倒计时、开启番茄专注或番茄休息、暂停、继续、重置、查状态）。",
        {
            {.name = "action", .description = "start (countdown), pomodoro (25m focus), pomodoro_break (5m break), pause, resume, reset, status.",
             .type = service::FunctionValueType::String},
            {.name = "seconds", .description = "Required for start; optional custom seconds for pomodoro/pomodoro_break.",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(0.0)},
        }, timer_callback);
    add("Memo.Add", "添加语音便签/备忘录。仅用于没有具体提醒时间的记事（如“记住买牛奶”“帮我记一下快递单号”）；若用户说了具体时间要提醒（如“记得晚上8点提醒我买牛奶”），必须改用 Alarm.Set 并填 label，切勿用本工具。",
        {
            {.name = "text", .description = "需要记录的便签内容。", .type = service::FunctionValueType::String},
        }, memo_add_callback);
    add("Memo.List", "查看手表上保存的全部语音便签/备忘录（含编号、内容与是否已完成）。", {}, memo_list_callback);
    add("Music.Preferences", "查询或保存默认音乐播放器，只有用户明确确认设置时才传 app。收到 choose_player 应先询问，保存后继续原请求。",
        {{.name = "app", .description = "music 原音乐，netease 网易云，unset 清除，留空查询。",
          .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())}},
        music_preferences_callback);
    add("Woodfish.Strike", "敲一下电子木鱼并计数。只打开木鱼用 App.Open(woodfish)。", {}, [](service::FunctionParameterMap &&) {
        if (!queue_terminal_voice_action([] { Display::get_instance().strike_woodfish(); })) {
            return make_camera_error_result("木鱼操作繁忙");
        }
        return music_json({{"ok", true}, {"status", "queued"}});
    });
    add("Memo.Done", "将指定编号的便签标记为已完成或未完成。先用 Memo.List 查编号。",
        {
            {.name = "id", .description = "Memo ID from Memo.List.", .type = service::FunctionValueType::Number},
            {.name = "done", .description = "1 for done, 0 for undone.", .type = service::FunctionValueType::Number,
             .default_value = service::FunctionValue(1.0)},
        }, memo_done_callback);
    add("Memo.Delete", "删除指定编号的语音便签。先用 Memo.List 查编号。",
        {
            {.name = "id", .description = "Memo ID from Memo.List.", .type = service::FunctionValueType::Number},
        }, memo_delete_callback);
    auto result = XiaoZhiHelper::call_function_sync<boost::json::array>(
        XiaoZhiHelper::FunctionId::AddMCP_ToolsWithCustomFunction,
        BROOKESIA_DESCRIBE_TO_JSON(tools).as_array());
    if (!result) {
        s_registered.store(false, std::memory_order_release);
        BROOKESIA_LOGE("Failed to add watch App/Music MCP tools: %1%", result.error());
        return false;
    }
    BROOKESIA_LOGI("Added XiaoZhi watch MCP tools: %1%", result.value());
    return true;
}
} // namespace

namespace camera_preview {

bool begin(std::string &error_message)
{
    std::lock_guard<std::mutex> lock(camera_mutex);

    /* The encoder produces the MJPEG frames; the decoder service is also started because
     * its sink is what pulls frames through the pipeline. The preview page decodes the
     * JPEG itself, so the decoder's own output is ignored. */
    camera_preview_enabled.store(true);

    if (!ensure_camera_video_encoder_started(error_message)) {
        camera_preview_enabled.store(false);
        BROOKESIA_LOGE("Failed to open camera video encoder: %1%", error_message);
        return false;
    }
    if (!ensure_camera_video_decoder_started(error_message)) {
        BROOKESIA_LOGW("Failed to start camera video decoder sink: %1%", error_message);
    }

    camera_frame_ready_connection.disconnect();
    if (!subscribe_camera_frame_event(error_message)) {
        camera_preview_enabled.store(false);
        return false;
    }

    {
        std::lock_guard<std::mutex> preview_lock(camera_preview_mutex);
        camera_preview_frame.clear();
        camera_preview_frame_seq = 0;
    }

    BROOKESIA_LOGI("Camera preview started (MJPEG frames to UI)");
    return true;
}

void end()
{
    std::lock_guard<std::mutex> lock(camera_mutex);

    camera_preview_enabled.store(false);
    {
        std::lock_guard<std::mutex> preview_lock(camera_preview_mutex);
        camera_preview_frame.clear();
        camera_preview_frame_seq = 0;
    }

    close_camera_video_pipeline();
    BROOKESIA_LOGI("Camera preview stopped");
}

bool is_running()
{
    return camera_preview_enabled.load() && camera_video_encoder_started;
}

bool read_frame(uint8_t *dst, size_t capacity, size_t &size)
{
    if ((dst == nullptr) || !camera_preview_enabled.load()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(camera_preview_mutex);
    if (camera_preview_frame.empty() || (camera_preview_frame.size() > capacity)) {
        return false;
    }

    size = camera_preview_frame.size();
    memcpy(dst, camera_preview_frame.data(), size);
    return true;
}

} // namespace camera_preview
