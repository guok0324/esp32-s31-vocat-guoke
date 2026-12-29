/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <algorithm>
#include "modules/audio/music_reply.hpp"
#include "modules/audio/media_focus.hpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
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
#include "brookesia/expression_emote/island.hpp"
#include "modules/media/music_downloader.hpp"
#include "brookesia/service_helper/media/bt_speaker.hpp"
#include "private/utils.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/screens/netease.hpp"
#include "modules/game/game_stats.hpp"
#include "modules/doodle/doodle_store.hpp"
#include "modules/media/netease_cache.hpp"
#include "modules/general_services.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/hardware/status_led.hpp"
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
static std::atomic<bool> s_has_voice_caption{false};
static std::atomic<bool> s_wake_word_flashing{false};
static std::atomic<int64_t> s_last_start_us{0};
static constexpr int64_t kPostStartWakeupSuppressUs = 3000000LL; // 3 s

bool ai_agents_is_started()
{
    return s_agent_started.load(std::memory_order_acquire);
}

bool ai_agents_page_allows_conversation(const std::string &screen_name)
{
    if (s_wake_word_flashing.load(std::memory_order_acquire)) return false;
    if (screen_name == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) return true;
    if (watch_config::get().music_voice_wake &&
        (screen_name == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease) ||
         screen_name == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music))) {
        return true;
    }
    return false;
}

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
           s_conversation_enabled.load() && !s_wake_word_flashing.load(std::memory_order_acquire) &&
           !esp_brookesia::hal::AudioDevice::get_instance().is_voice_capture_active();
}

void ai_agents_sleep_after_navigation()
{
    if (s_agent_started.load() && (!s_conversation_enabled.load() || s_agent_awake.load(std::memory_order_acquire))) {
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

static std::string translate_agent_speaking_text(const std::string &text)
{
    if (text.empty()) {
        return text;
    }
    // Sentence captions may name a tool before the actual MCP dispatch. Only
    // translate a leading tool token, never mentions in a spoken sentence.
    const std::string lower = to_lower_ascii(text);
    std::string_view low(lower);
    const auto first = low.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    low.remove_prefix(first);
    const bool marker = low.front() == '%';
    if (marker) {
        const auto start = low.find_first_not_of(" \t", 1);
        if (start == std::string_view::npos) return text;
        low.remove_prefix(start);
    }
    const bool prefixed = low.starts_with("custom.") || low.starts_with("service.");
    const auto end = low.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_.");
    if (!prefixed && !marker && end != std::string_view::npos) return text;
    low = low.substr(0, end);
    while (low.ends_with('.')) low.remove_suffix(1);
    if (prefixed) low.remove_prefix(low.starts_with("custom.") ? 7 : 8);
    if (low == "conversation.end") return {};
    if (low.starts_with("device.control")) return "设置设备中";
    if (low.starts_with("device.")) return "查询设备信息中";
    if (low.starts_with("watch.guide")) return "查询中";
    if (low.starts_with("wheel.configure")) return "设置转盘中";
    if (low.starts_with("alarm.control")) return "设置闹钟中";
    if (low.starts_with("music.like")) return "收藏歌曲中";
    if (low == "cam" || low == "camera") return "正在打开摄像头...";
    if (low.starts_with("takephoto") || low.starts_with("take_photo")) {
        return "正在打开摄像头...";
    }
    if (low.starts_with("camera.close")) {
        return "关闭摄像头中";
    }
    if (low.starts_with("camera.")) {
        return "正在打开摄像头...";
    }
    if (low.starts_with("alarm.set")) {
        return "正在设置闹钟...";
    }
    if (low.starts_with("alarm.delete")) {
        return "正在删除闹钟...";
    }
    if (low.starts_with("alarm.list")) {
        return "正在查看闹钟...";
    }
    if (low.starts_with("weather.")) {
        return "正在查询天气...";
    }
    if (low.starts_with("music.search")) {
        return "搜索音乐中";
    }
    // These are planning markers. Announce playback only at actual handoff.
    if (low == "music.play" || low == "music.control") return {};
    if (low.starts_with("music.download")) {
        return "下载音乐中";
    }
    if (low.starts_with("music.list")) {
        return "查看曲库中";
    }
    if (low.starts_with("music.preferences")) {
        return "设置播放器中";
    }
    if (low.starts_with("music.status") || low.starts_with("music.jobstatus")) {
        return "查询音乐状态";
    }
    if (low.starts_with("memo.add")) {
        return "记录便签中";
    }
    if (low.starts_with("memo.list")) {
        return "查看便签中";
    }
    if (low.starts_with("memo.")) {
        return "更新便签中";
    }
    if (low.starts_with("timer.")) {
        return "控制计时器中";
    }
    if (low.starts_with("woodfish.")) {
        return "敲木鱼中";
    }
    if (low.starts_with("app.open")) {
        return "打开应用中";
    }
    // End-of-turn and unknown protocol markers must not displace the last
    // real caption or prevent the normal listening/idle transition.
    return prefixed || (marker && low.find('.') != std::string_view::npos) ? std::string{} : text;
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

    // Skip low-level Service.Device.* HAL introspection tools (Custom.Device.Status already covers watch status)
    // so all watch Custom.* tools stay within XiaoZhi's 32-tool / single-page tools/list budget.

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
std::string s_bt_music_artist;

std::atomic<bool> s_wifi_connecting_banner{false};
std::atomic<bool> s_local_music_playing{false};
// Presentation state only. Never resume, pause or claim the audio service
// while an async lookup is in flight. Protected by s_bt_music_mu.
bool s_local_music_output = false;
int64_t s_music_hold_until = 0;
uint32_t s_music_lookup = 0;
std::string s_lookup_title;
int64_t s_lookup_until = 0;
uint32_t s_output_query = 0;
std::string s_local_music_title;
enum class EmoteBanner { None, Activity, XiaoZhiBinding };
std::atomic<EmoteBanner> s_emote_banner{EmoteBanner::None};
std::string s_local_music_url;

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

/* Camera voice shutter session (silent XiaoZhi ASR listener for 拍照 / 录像 keywords) */
std::mutex s_cam_voice_mu;
std::atomic<bool> s_cam_voice_active{false};
std::atomic<bool> s_cam_voice_sleep_sent{false};
std::atomic<int64_t> s_cam_voice_suppress_until_us{0};
uint32_t s_cam_voice_session_id = 0;
int64_t s_cam_voice_deadline_us = 0;
std::function<void(bool)> s_cam_voice_on_cmd;
std::function<void(const std::string &)> s_cam_voice_on_err;

bool cam_voice_suppresses_mcp()
{
    return s_cam_voice_active.load(std::memory_order_acquire) ||
           esp_timer_get_time() < s_cam_voice_suppress_until_us.load(std::memory_order_acquire);
}

service::FunctionResult make_cam_voice_ignored_result()
{
    return service::FunctionResult{
        .success = true,
        .data = service::FunctionValue(std::string("{\"ok\":true,\"ignored\":\"camera_voice_shutter\"}")),
    };
}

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

    ai_agents_set_conversation_enabled(
        ai_agents_page_allows_conversation(Display::get_instance().current_screen_name()));
    if (interrupt_tts) {
        (void)AgentHelper::call_function_async(AgentHelper::FunctionId::InterruptSpeaking);
    }
    if (s_agent_started.load()) {
        (void)AgentHelper::call_function_async(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
    }
    status_led::set(status_led::Source::VoiceListening, false);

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
    bool announce_play = false;
};
std::mutex s_voice_music_mutex;
std::optional<VoiceMusicRequest> s_voice_music;
uint32_t s_voice_music_generation = 0;
bool s_voice_music_ready = false;
watch_audio::MusicReply s_music_reply;
std::atomic_bool s_drop_music_repeat{false};
bool s_voice_page_exit = false;

// An ordinary spoken acknowledgement does not guarantee an MCP Conversation.End.
// Only a whole, unambiguous USER command arms this fallback, never assistant text.
bool is_dismiss_command(const std::string &raw)
{
    if (raw.empty() || raw.size() > 96 ||
        raw.find_first_of("?\"'") != std::string::npos ||
        raw.find("？") != std::string::npos || raw.find("“") != std::string::npos ||
        raw.find("‘") != std::string::npos || raw.find("’") != std::string::npos ||
        raw.find("「") != std::string::npos || raw.find("《") != std::string::npos) return false;
    auto text = trim_voice_text(raw);
    for (std::string_view wake : {"你好小智", "小智小智", "小智"}) {
        if (text.starts_with(wake)) {
            text = trim_voice_text(text.substr(wake.size()));
            break;
        }
    }
    for (std::string_view prefix : {"请你", "你先", "请", "你"}) {
        if (text.starts_with(prefix)) {
            text = trim_voice_text(text.substr(prefix.size()));
            break;
        }
    }
    return text == "退下" || text == "退下吧" || text == "退下了" ||
           text == "可以退下了" || text == "结束对话" || text == "退出对话";
}

// Spoken captions are presentation, not the continuation contract. A genuine
// Conversation.End or completed one-shot control takes the same path regardless
// of its position relative to TTS start/stop. A direct command is only a backup.
enum class VoiceEnd { None, Explicit, Control, Model };
std::atomic<bool> s_dismiss_pending{false};
VoiceEnd s_voice_end = VoiceEnd::None;
bool s_dismiss_reply_started = false;
bool s_dismiss_reply_stopped = false;
unsigned s_dismiss_attempts = 0;
bool s_dismiss_queue_busy = false;
uint32_t s_dismiss_request_ms = 0;
uint32_t s_voice_turn = 0;
uint32_t s_dismiss_reply_token = 0;
std::atomic_bool s_restore_listening{false};

uint32_t dismiss_now_ms()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

bool dismiss_allowed_locked()
{
    return s_agent_awake.load() && !s_voice_search_active.load() && !s_cam_voice_active.load() &&
           s_conversation_enabled.load() && !s_voice_music && !s_voice_page_exit;
}

void reset_voice_turn()
{
    std::lock_guard lock(s_voice_music_mutex);
    ++s_voice_turn;
    s_music_reply.reset();
    s_drop_music_repeat.store(false);
    s_dismiss_reply_token = 0;
    s_restore_listening.store(false);
    s_voice_end = VoiceEnd::None;
    s_dismiss_reply_started = s_dismiss_reply_stopped = false;
    s_dismiss_attempts = 0;
    s_dismiss_pending.store(false);
}

bool request_voice_end(VoiceEnd source)
{
    std::lock_guard lock(s_voice_music_mutex);
    if (!dismiss_allowed_locked()) return false;
    if (!s_dismiss_pending.load()) {
        s_dismiss_attempts = 0;
        s_dismiss_queue_busy = false;
        s_dismiss_request_ms = dismiss_now_ms();
        s_dismiss_pending.store(true);
    }
    // An explicit fallback cannot hide a model decision that arrived first.
    if (source > s_voice_end) s_voice_end = source;
    ESP_LOGI("VoCatVoice", "End decision turn=%u source=%u started=%d complete=%d",
             static_cast<unsigned>(s_voice_turn), static_cast<unsigned>(source),
             s_dismiss_reply_started, s_dismiss_reply_stopped);
    return true;
}

bool try_dismiss(uint32_t completed_token)
{
    unsigned attempt;
    unsigned turn;
    bool normal;
    {
        std::lock_guard lock(s_voice_music_mutex);
        if (completed_token && completed_token != s_dismiss_reply_token) return false;
        if (completed_token && s_dismiss_reply_started) s_dismiss_reply_stopped = true;
        if (!s_dismiss_pending.load()) return false;
        if (!dismiss_allowed_locked()) {
            s_dismiss_pending.store(false);
            return false;
        }
        const auto now = dismiss_now_ms();
        normal = s_dismiss_reply_stopped;
        // Once TTS has started, ONLY the stream's terminal transition may
        // consume the decision. Never turn a mid-reply timer into a Sleep.
        if (!normal && (s_dismiss_reply_started || (!s_dismiss_attempts && now - s_dismiss_request_ms < 10000U))) return false;
        if (s_dismiss_attempts && now - s_dismiss_request_ms < 2000U) return true;
        if (s_dismiss_attempts >= 3) {
            ESP_LOGW("VoCatVoice", "End unconfirmed, reverting to normal conversation");
            s_restore_listening.store(true);
            s_dismiss_pending.store(false);
            return false;
        }
        s_dismiss_queue_busy = false;
        attempt = ++s_dismiss_attempts;
        turn = s_voice_turn;
        s_dismiss_request_ms = now;
    }
    ESP_LOGI("VoCatVoice", "End sleep turn=%u complete=%d attempt=%u", turn, normal, attempt);
    if (!AgentHelper::call_function_async(AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep))) {
        ESP_LOGW("VoCatVoice", "End sleep queue busy");
        std::lock_guard lock(s_voice_music_mutex);
        if (s_voice_turn == turn) s_dismiss_queue_busy = true;
        return false; // do not fake a sleeping device; next poll retries
    }
    return true;
}

bool voice_end_queued()
{
    std::lock_guard lock(s_voice_music_mutex);
    return s_dismiss_pending.load() && !s_dismiss_queue_busy;
}

bool voice_handoff_pending()
{
    std::lock_guard lock(s_voice_music_mutex);
    return s_voice_music.has_value() || s_voice_page_exit || (s_dismiss_pending.load() && !s_dismiss_queue_busy);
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
    if (!request || watch_intercom::busy() || watch_audio::high_priority()) return;
    Display::get_instance().post_backend_task([request = std::move(*request)]() mutable {
        if (watch_intercom::busy() || watch_audio::high_priority()) return;
        if (request.announce_play) {
            ESP_LOGI("VoCatVoice", "Music handoff after reply");
            show_emote_system_hint("正在播放");
        }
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
            if (generation != s_voice_music_generation ||
                (!s_voice_music && !s_voice_page_exit)) return;
            s_voice_music_ready = s_voice_music.has_value();
            page_exit = std::exchange(s_voice_page_exit, false);
        }
        if (page_exit) {
            ai_agents_set_conversation_enabled(
                ai_agents_page_allows_conversation(Display::get_instance().current_screen_name()));
        }
        if (!ai_agents_conversation_active()) {
            launch_voice_music();
            return;
        }
        ESP_LOGI("VoCatVoice", "Reply finished, ending conversation for %s",
                 page_exit ? "navigation" : "music");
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

void end_voice_after_single_turn()
{
    (void)request_voice_end(VoiceEnd::Control);
}
} // namespace

extern "C" void vocat_xiaozhi_new_turn(const char *utterance)
{
    reset_voice_turn();
    // Consume the explicit fallback in input order; a delayed UI caption must
    // never attach a previous user's command to a newer model decision.
    if (utterance && !s_voice_search_active.load() && !s_cam_voice_active.load() &&
        is_dismiss_command(utterance)) (void)request_voice_end(VoiceEnd::Explicit);
}

extern "C" void vocat_xiaozhi_reply_started(uint32_t token)
{
    std::lock_guard lock(s_voice_music_mutex);
    s_drop_music_repeat.store(false);
    s_dismiss_reply_token = token;
    s_dismiss_reply_started = true;
    s_dismiss_reply_stopped = false;
}

extern "C" bool vocat_xiaozhi_reply_finished(uint32_t token)
{
    {
        std::lock_guard lock(s_voice_music_mutex);
        if (token == s_dismiss_reply_token && (s_voice_music || s_voice_page_exit)) return true;
    }
    return try_dismiss(token);
}

extern "C" void vocat_xiaozhi_retry_reply(bool restore) __attribute__((weak));

void ai_agents_poll_voice_exit()
{
    watch_audio::retry_focus();
    if (s_dismiss_pending.load()) (void)try_dismiss(0);
    if (vocat_xiaozhi_retry_reply != nullptr) vocat_xiaozhi_retry_reply(s_restore_listening.exchange(false));
}

bool ai_agents_is_bt_music_playing()
{
    return s_bt_music_playing.load(std::memory_order_acquire);
}

static std::atomic<int64_t> s_boot_ready_us{0};

bool ai_agents_boot_ready()
{
    const auto ready = s_boot_ready_us.load();
    return ready && esp_timer_get_time() - ready >= expression::island::link_hold_ms * 1000LL;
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

namespace {
using IslandItem = expression::island::Item;
std::atomic<IslandItem> s_choice{IslandItem::Clock};
std::atomic<uint32_t> s_view_epoch{0};
std::atomic<uint32_t> s_notice_id{0};
std::atomic<bool> s_refresh_pending{false};
std::atomic<bool> s_refresh_dirty{false};
}

void ai_agents_music_resolving(uint32_t request, const std::string &title)
{
    {
        std::lock_guard lock(s_bt_music_mu);
        s_music_lookup = request;
        s_lookup_title = title;
        s_lookup_until = esp_timer_get_time() + 15000000;
    }
    ai_agents_refresh_bt_emote_banner();
}

void ai_agents_music_resolved(uint32_t request)
{
    {
        std::lock_guard lock(s_bt_music_mu);
        if (s_music_lookup != request) return;
        s_music_lookup = 0;
        s_lookup_title.clear();
        s_lookup_until = 0;
    }
    ai_agents_refresh_bt_emote_banner();
}

void ai_agents_next_island_item()
{
    const auto pair = expression::island::Pair::from(expression::island::visible.load());
    if (pair.other == IslandItem::Clock) return;
    s_choice.store(pair.other);
    ai_agents_refresh_bt_emote_banner();
}

void ai_agents_refresh_bt_emote_banner()
{
    // May be called by the esp_timer thread or a media callback. Coalesce
    // events outside those tasks instead of taking SD/voice locks there.
    s_refresh_dirty.store(true);
    if (s_refresh_pending.exchange(true)) return;
    if (!Display::get_instance().post_backend_task([] {
        s_refresh_dirty.store(false);
        lib_utils::FunctionGuard complete([] {
            s_refresh_pending.store(false);
            if (s_refresh_dirty.exchange(false)) ai_agents_refresh_bt_emote_banner();
        });
        if (!EmoteHelper::is_available() || Display::get_instance().current_screen_name() != "Emote") return;
        using namespace expression::island;
        auto &cloud = watch_cloud::CloudClient::get_instance();
        const bool viewing = cloud.viewing();
        const bool awake = s_agent_awake.load();
        const bool bt = s_bt_music_playing.load();
        const auto snap = media::MusicSession::get_instance().snapshot(false);
        const auto now = esp_timer_get_time();
        bool output, resolving, held;
        std::string title;
        std::string bt_artist;
        {
            std::lock_guard lock(s_bt_music_mu);
            resolving = s_lookup_until > now;
            held = s_music_hold_until > now;
            output = s_local_music_output;
            title = bt ? s_bt_music_title : resolving ? s_lookup_title : s_local_music_title;
            if (bt) bt_artist = s_bt_music_artist;
        }
        const bool buffering = snap.state == media::PlayStatus::Buffering;
        const bool playing = bt || resolving || (s_local_music_playing.load() &&
            !snap.explicitly_stopped && !snap.netease_source_unavailable &&
            snap.state != media::PlayStatus::Paused && snap.state != media::PlayStatus::Error &&
            (output || held || buffering));
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
        if (!viewing && !awake && playing && vocat_shell_reaction_active()) return;
#endif
        expression::Emote::get_instance().set_music_active(playing && !viewing && !awake &&
            !watch_intercom::foreground_call());
        if (awake && !viewing) return;
        const auto cs = cloud.snapshot();
        const auto ts = Display::get_instance().timer_snapshot();
        const auto dl = media::MusicDownloader::get_instance().status();
        using O = watch_cloud::OtaStage;
        const auto notice = watch_alarm::AlarmManager::get_instance().recent_notification();
        const auto notice_id = notice ? notice->id : 0U;
        const bool arrived = s_notice_id.exchange(notice_id) != notice_id && notice_id;
        unsigned mask = notice ? bit(Item::Notice) : 0;
        if (viewing) mask |= bit(Item::Monitor);
        if (cs.xiaozhi_state.starts_with("pending")) mask |= bit(Item::Binding);
        if (cs.ota_stage == O::Downloading || cs.ota_stage == O::Verifying || cs.ota_ready_to_install)
            mask |= bit(Item::Update);
        if ((ts.is_countdown || ts.is_pomodoro) && ts.running && ts.remaining_ms) mask |= bit(Item::Timer);
        if (playing) mask |= bit(Item::Music);
        if (dl.state == media::DownloadState::Downloading) mask |= bit(Item::Download);
        if (cs.internet_offline) mask |= bit(Item::Network);
        const uint32_t epoch = viewing ? cloud.viewing_epoch() : 0;
        const auto last_view = s_view_epoch.exchange(epoch);
        auto choice = s_choice.load();
        if (arrived || !(mask & bit(choice)) || (viewing && last_view != epoch)) {
            s_choice.compare_exchange_strong(choice, Item::Clock);
            choice = Item::Clock;
        }
        auto pair = select(mask, choice, viewing && last_view != epoch);
        std::string msg;
        switch (pair.primary) {
        case Item::Notice:
            msg = notice ? notice->title : "新通知";
            std::replace_if(msg.begin(), msg.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
            break;
        case Item::Monitor: msg = "远程监控中"; break;
        case Item::Binding: msg = "未绑定小智"; break;
        case Item::Network: msg = "外网连接异常"; break;
        case Item::Update:
            msg = cs.ota_ready_to_install ? "更新待安装" : cs.ota_stage == O::Verifying ?
                "正在校验" : "系统下载 " + std::to_string(cs.ota_progress) + "%";
            break;
        case Item::Download: msg = "音乐下载 " + std::to_string(dl.percent) + "%"; break;
        case Item::Timer: {
            const unsigned sec = (ts.remaining_ms + 999ULL) / 1000ULL;
            char buf[40];
            std::snprintf(buf, sizeof(buf), "%s %02u:%02u", !ts.is_pomodoro ? "倒计时" :
                          ts.is_break ? "番茄休息" : "番茄专注", sec / 60, sec % 60);
            msg = buf;
            break;
        }
        case Item::Music: {
            if (!bt && !resolving && !buffering && output &&
                snap.source == media::MusicSource::Netease && !snap.current_lyric.empty()) {
                msg = snap.current_lyric;
                std::replace_if(msg.begin(), msg.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
            } else {
                auto trim_sv = [](std::string_view sv) {
                    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n'))
                        sv.remove_prefix(1);
                    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n'))
                        sv.remove_suffix(1);
                    return sv;
                };
                auto is_generic_artist = [](std::string_view a) {
                    return a.empty() || a == "在线曲库" || a == "在线音乐" || a == "SD卡音乐" ||
                           a == "SD音乐" || a == "SD卡" || a == "本地音乐" || a == "网易云音乐";
                };
                std::string track_title = title;
                if (track_title.empty() && !resolving) track_title = snap.title;
                std::string track_artist = bt ? bt_artist :
                    (!resolving || (!track_title.empty() && track_title == snap.title) ? snap.artist : std::string{});
                const auto clean_title = trim_sv(track_title);
                const auto clean_artist = trim_sv(track_artist);
                if (clean_title.empty()) {
                    msg = bt ? "蓝牙音乐播放中" : "正在播放";
                } else if (!is_generic_artist(clean_artist) && clean_artist != clean_title &&
                           !clean_title.ends_with(std::string(" - ") + std::string(clean_artist))) {
                    msg = "正在播放：" + std::string(clean_title) + " - " + std::string(clean_artist);
                } else {
                    msg = "正在播放：" + std::string(clean_title);
                }
                std::replace_if(msg.begin(), msg.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
            }
            break;
        }
        default: break;
        }
        if (s_agent_awake.load() && !viewing) return;
        // Send identity and text as one value. Never resolve an older asynchronous
        // message using the current selection. Only new notice IDs retrigger a bounce.
        const auto seq = ++sequence;
        const auto shown = visible.load();
        if (!mask && s_emote_banner.load() == EmoteBanner::None && shown &&
            Pair::from(static_cast<uint16_t>(shown)).primary == Item::Clock) return;
        const auto key = pair.primary == Item::Notice || pair.other == Item::Notice ? notice_id : 0U;
        char header[40];
        std::snprintf(header, sizeof(header), "@island/%08x/%04x/%08x/", unsigned(seq), unsigned(pair.pack()), unsigned(key));
        if (EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Music), std::string(header) + msg)) {
            s_emote_banner.store(!mask ? EmoteBanner::None :
                pair.primary == Item::Binding ? EmoteBanner::XiaoZhiBinding : EmoteBanner::Activity);
        }
    })) s_refresh_pending.store(false);
}

static void refresh_local_music_output()
{
    if (!AudioPlaybackHelper::is_available()) return;
    uint32_t query;
    {
        std::lock_guard lock(s_bt_music_mu);
        query = ++s_output_query;
    }
    AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::GetPlaybackStatus,
        [query](service::FunctionResult &&result) {
            if (!result.success) return;
            const auto &status = result.get_data<boost::json::object>();
            const auto *url = status.if_contains("url");
            const auto *state = status.if_contains("state");
            if (!state || !state->is_string()) return;
            {
                std::lock_guard lock(s_bt_music_mu);
                if (query != s_output_query) return;
                const bool same = url && url->is_string() && !s_local_music_url.empty() &&
                    std::string_view(url->as_string()) == s_local_music_url;
                // One background status poll may elapse between EOF and
                // selecting the successor. A real pause never gets this grace.
                if (state->as_string() == "Paused" && same) s_music_hold_until = 0;
                else if (state->as_string() == "Idle" && s_local_music_output)
                    s_music_hold_until = esp_timer_get_time() + 1500000;
                s_local_music_output = same && state->as_string() == "Playing";
                if (s_local_music_output) s_music_hold_until = 0;
            }
            ai_agents_refresh_bt_emote_banner();
        });
}

void ai_agents_invalidate_music_resume()
{
    {
        std::lock_guard lock(s_voice_music_mutex);
        s_voice_music.reset();
        s_voice_music_ready = false;
    }
    watch_audio::playback_focus.cancel_resume();
}

namespace watch_audio {
namespace {
std::mutex reconcile_mu;
std::atomic_bool dirty{false}, queued{false};
std::atomic_bool bt_paused{false};
service::helper::FocusTicket bt_ticket;
std::string bt_title;
std::atomic<uint32_t> bt_generation{0};
uint32_t paused_generation = 0;

bool reconcile_bt()
{
    if (!BtSpeakerHelper::is_running()) {
        bt_ticket.clear();
        bt_paused.store(false);
        return true;
    }
    if (!s_bt_music_playing.load() && !bt_ticket.active()) return true;
    const auto generation = bt_generation.load();
    const auto intent = playback_focus.intent();
    const auto state = BtSpeakerHelper::call_function_sync<boost::json::object>(BtSpeakerHelper::FunctionId::GetState);
    BtSpeakerHelper::State st{};
    if (!state || !BROOKESIA_DESCRIBE_FROM_JSON(*state, st)) return false;
    const bool connected = st.is_started && st.is_connected && st.connection;
    if (!connected || generation != paused_generation ||
        !bt_ticket.matches(st.connection->connection_id, playback_focus) ||
        (!bt_title.empty() && !st.metadata.title.empty() && bt_title != st.metadata.title)) {
        bt_ticket.clear();
        bt_paused.store(false);
    }
    if (!connected || generation != bt_generation.load()) return true;
    if (playback_focus.held()) {
        if (!st.is_music_active) return true;
        if (!BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Pause)) return false;
        bt_title = st.metadata.title;
        paused_generation = generation;
        bt_ticket.remember(st.connection->connection_id, intent);
        bt_paused.store(true);
    } else if (bt_ticket.active()) {
        if (!st.is_music_active && bt_ticket.matches(st.connection->connection_id, playback_focus) &&
            generation == bt_generation.load() && !playback_focus.held()) {
            if (!BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Resume)) return false;
        }
        bt_ticket.clear();
        bt_paused.store(false);
    }
    return true;
}
} // namespace

bool sync_focus()
{
    std::lock_guard guard(reconcile_mu);
    const bool local = !AudioPlaybackHelper::is_running() ||
        bool(AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::SyncPlaybackFocus));
    const bool bt = reconcile_bt();
    if (!local || !bt) dirty.store(true);
    return local && bt;
}

void retry_focus()
{
    if (!dirty.load() || queued.exchange(true)) return;
    if (!Display::get_instance().post_backend_task([] {
            // A focus change during a slow Pause must not be lost. Do not spin
            // on a failed service call; the existing maintenance tick retries it.
            do {
                dirty.store(false);
                if (!sync_focus()) {
                    queued.store(false);
                    return;
                }
            } while (dirty.load());
            queued.store(false);
            if (dirty.load()) retry_focus();
            ai_agents_refresh_bt_emote_banner();
        })) queued.store(false);
}

void set_owner(AudioOwner owner, bool active)
{
    if (!playback_focus.set(owner, active)) return;
    dirty.store(true);
    retry_focus();
}

void decoder_owner(bool active)
{
    // A successor can open while the previous detached worker is draining.
    static std::mutex mu;
    static unsigned workers = 0;
    std::lock_guard lock(mu);
    if (active) {
        if (++workers == 1) set_owner(AudioOwner::Decoder, true);
    } else if (workers && !--workers) set_owner(AudioOwner::Decoder, false);
}
} // namespace watch_audio

extern "C" bool vocat_external_audio_held()
{
    return watch_audio::playback_focus.held();
}

void ai_agents_camera_pause_audio() { watch_audio::set_owner(watch_audio::AudioOwner::Camera, true); }
void ai_agents_camera_resume_audio() { watch_audio::set_owner(watch_audio::AudioOwner::Camera, false); }

bool start_voice_capture_internal(
    bool is_memo,
    std::function<void(const std::string &status, bool finished)> on_status,
    std::function<void(const std::string &query)> on_query)
{
    if (watch_intercom::busy() || watch_audio::high_priority()) {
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

// Called synchronously on the chat transport before audio for a sentence.
extern "C" bool vocat_xiaozhi_repeated_music_caption(const char *caption)
{
    std::lock_guard lock(s_voice_music_mutex);
    const bool repeat = caption && s_voice_music && s_music_reply.observe(caption);
    s_drop_music_repeat.store(repeat, std::memory_order_release);
    if (repeat) ESP_LOGI("VoCatVoice", "Repeated playback confirmation skipped");
    return repeat;
}

extern "C" bool vocat_xiaozhi_drop_tts_audio()
{
    return watch_audio::high_priority() || s_drop_music_repeat.load(std::memory_order_acquire) || cam_voice_suppresses_mcp() || s_voice_search_active.load(std::memory_order_acquire);
}

int ai_agents_detect_camera_voice_command(const std::string &text)
{
    if (text.empty()) return 0;
    static constexpr const char *kNegPhoto[] = {
        "不要拍", "别拍", "不拍", "取消拍", "先不拍", "不用拍",
    };
    static constexpr const char *kNegVideo[] = {
        "不要录", "别录", "不录", "取消录", "先不录", "不用录", "停止录", "别拍视频", "不拍视频",
    };
    static constexpr const char *kVideoKw[] = {
        "录像", "录视频", "拍视频", "拍个视频", "录个视频", "录一段", "拍录像", "录个像", "录一下", "开始录",
    };
    static constexpr const char *kPhotoKw[] = {
        "拍照", "拍张照", "拍一张", "拍个照", "拍照片", "拍张照片", "拍个照片", "照相", "照张相", "拍一下", "咔嚓", "茄子",
    };
    auto has_any = [&](const char *const *list, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            if (text.find(list[i]) != std::string::npos) return true;
        }
        return false;
    };
    const bool hit_video = has_any(kVideoKw, sizeof(kVideoKw) / sizeof(kVideoKw[0])) &&
                           !has_any(kNegVideo, sizeof(kNegVideo) / sizeof(kNegVideo[0]));
    if (hit_video) return 2;
    const bool hit_photo = has_any(kPhotoKw, sizeof(kPhotoKw) / sizeof(kPhotoKw[0])) &&
                           !has_any(kNegPhoto, sizeof(kNegPhoto) / sizeof(kNegPhoto[0]));
    if (hit_photo) return 1;
    return 0;
}

bool ai_agents_start_camera_voice_shutter(
    std::function<void(bool is_video)> on_command,
    std::function<void(const std::string &error)> on_error)
{
    if (watch_intercom::busy() || watch_audio::high_priority()) {
        if (on_error) on_error("通话中不可用");
        return false;
    }
    if (!AI_Agents::get_instance().is_wifi_connected()) {
        if (on_error) on_error("语音快门需联网");
        return false;
    }
    const auto cloud_snap = watch_cloud::CloudClient::get_instance().snapshot();
    if (!s_agent_activated_once.load(std::memory_order_acquire) && cloud_snap.xiaozhi_state != "activated") {
        if (on_error) on_error("请先绑定小智");
        return false;
    }
    if (!s_agent_started.load() || !AI_Agents::get_instance().is_ready_for_voice_search()) {
        if (on_error) on_error("小智未就绪，请稍候");
        return false;
    }

    uint32_t sid = 0;
    {
        std::lock_guard lock(s_cam_voice_mu);
        sid = ++s_cam_voice_session_id;
        s_cam_voice_deadline_us = esp_timer_get_time() + 90LL * 1000000LL;
        s_cam_voice_on_cmd = std::move(on_command);
        s_cam_voice_on_err = std::move(on_error);
        s_cam_voice_sleep_sent.store(false, std::memory_order_release);
        s_cam_voice_active.store(true, std::memory_order_release);
    }
    ESP_LOGI("CamVoice", "Camera voice shutter armed sid=%lu", static_cast<unsigned long>(sid));
    status_led::set(status_led::Source::VoiceListening, true);
    ai_agents_set_conversation_enabled(true);
    const bool ok = AgentHelper::call_function_async(
        AgentHelper::FunctionId::TriggerGeneralAction,
        BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::WakeUp),
        [sid](service::FunctionResult &&res) {
            if (res.success) return;
            std::function<void(const std::string &)> cb;
            {
                std::lock_guard lock(s_cam_voice_mu);
                if (!s_cam_voice_active.load(std::memory_order_acquire) || sid != s_cam_voice_session_id) return;
                s_cam_voice_active.store(false, std::memory_order_release);
                cb.swap(s_cam_voice_on_err);
                s_cam_voice_on_cmd = {};
            }
            status_led::set(status_led::Source::VoiceListening, false);
            ai_agents_set_conversation_enabled(
                ai_agents_page_allows_conversation(Display::get_instance().current_screen_name()));
            if (cb) cb("语音快门启动失败");
        });
    if (!ok) {
        std::lock_guard lock(s_cam_voice_mu);
        if (sid == s_cam_voice_session_id) {
            s_cam_voice_active.store(false, std::memory_order_release);
            s_cam_voice_on_cmd = {};
            s_cam_voice_on_err = {};
        }
        status_led::set(status_led::Source::VoiceListening, false);
        ai_agents_set_conversation_enabled(
            ai_agents_page_allows_conversation(Display::get_instance().current_screen_name()));
        return false;
    }
    return true;
}

void ai_agents_stop_camera_voice_shutter()
{
    bool was_active = false;
    {
        std::lock_guard lock(s_cam_voice_mu);
        was_active = s_cam_voice_active.exchange(false, std::memory_order_acq_rel);
        ++s_cam_voice_session_id;
        s_cam_voice_deadline_us = 0;
        s_cam_voice_on_cmd = {};
        s_cam_voice_on_err = {};
    }
    if (!was_active) return;
    ESP_LOGI("CamVoice", "Camera voice shutter stopped");
    status_led::set(status_led::Source::VoiceListening, false);
    status_led::set(status_led::Source::VoiceSpeaking, false);
    ai_agents_set_conversation_enabled(
        ai_agents_page_allows_conversation(Display::get_instance().current_screen_name()));
    if (s_agent_started.load()) {
        (void)AgentHelper::call_function_async(AgentHelper::FunctionId::InterruptSpeaking);
        (void)AgentHelper::call_function_async(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
    }
}

static std::atomic<uint32_t> s_post_music_afe_flush_gen{0};

bool ai_agents_trigger_shell_music_wake()
{
    if (!s_agent_started.load(std::memory_order_acquire) ||
        s_wake_word_flashing.load(std::memory_order_acquire) ||
        watch_audio::high_priority() ||
        s_agent_awake.load(std::memory_order_acquire) ||
        s_cam_voice_active.load(std::memory_order_acquire) ||
        s_voice_search_active.load(std::memory_order_acquire)) {
        return false;
    }
    ESP_LOGI("VoCatVoice", "Double-tap shell wake triggered during music");
    watch_audio::set_owner(watch_audio::AudioOwner::Voice, true);
    ai_agents_set_conversation_enabled(true);
    Display::get_instance().return_to_emote_for_voice(true);
    const bool posted = AgentHelper::call_function_async(
        AgentHelper::FunctionId::TriggerGeneralAction,
        BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::WakeUp),
        [](esp_brookesia::service::FunctionResult &&res) {
            if (!res.success && !s_agent_awake.load(std::memory_order_acquire)) {
                ESP_LOGW("VoCatVoice", "Double-tap shell WakeUp failed: %s", res.error_message.c_str());
                watch_audio::set_owner(watch_audio::AudioOwner::Voice, false);
                ai_agents_refresh_conversation_gate();
            }
        });
    if (!posted) {
        watch_audio::set_owner(watch_audio::AudioOwner::Voice, false);
        ai_agents_refresh_conversation_gate();
        return false;
    }
    return true;
}

void ai_agents_refresh_conversation_gate()
{
    if (s_wake_word_flashing.load(std::memory_order_acquire)) {
        ai_agents_set_conversation_enabled(false);
        return;
    }
    if (s_voice_search_active.load(std::memory_order_acquire) ||
        s_cam_voice_active.load(std::memory_order_acquire)) {
        return;
    }
    const bool allow = ai_agents_page_allows_conversation(Display::get_instance().current_screen_name());
    ai_agents_set_conversation_enabled(allow);
    if (!allow && s_agent_started.load(std::memory_order_acquire) &&
        s_agent_awake.load(std::memory_order_acquire)) {
        AgentHelper::call_function_async(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
    }
}

void ai_agents_prepare_wake_word_flash()
{
    s_wake_word_flashing.store(true, std::memory_order_release);
    ++s_post_music_afe_flush_gen;
    ai_agents_set_conversation_enabled(false);
}

void ai_agents_finish_wake_word_flash_abort()
{
    s_wake_word_flashing.store(false, std::memory_order_release);
    ai_agents_refresh_conversation_gate();
}

static void schedule_post_music_afe_flush(int delay_ms = 220)
{
    const uint32_t gen = ++s_post_music_afe_flush_gen;
    auto scheduler = GeneralServices::get_instance().task_scheduler();
    if (!scheduler) return;
    (void)scheduler->post_delayed([gen]() {
        if (gen != s_post_music_afe_flush_gen.load(std::memory_order_acquire)) return;
        if (s_wake_word_flashing.load(std::memory_order_acquire) ||
            ai_agents_is_any_music_playing() || ai_agents_conversation_active() ||
            watch_intercom::busy() || watch_audio::high_priority()) return;
        Display::get_instance().post_backend_task([]() {
            if (!s_wake_word_flashing.load(std::memory_order_acquire) &&
                !ai_agents_is_any_music_playing() && !ai_agents_conversation_active() &&
                !watch_intercom::busy() && !watch_audio::high_priority()) {
                esp_brookesia::hal::AudioDevice::get_instance().reset_afe_wakeup(true);
            }
        });
    }, delay_ms);
}

void ai_agents_set_local_music_status(bool playing, bool paused, const std::string &title, const std::string &url)
{
    const bool prev = s_local_music_playing.exchange(playing, std::memory_order_acq_rel);
    bool title_changed = false;
    {
        std::lock_guard<std::mutex> lock(s_bt_music_mu);
        if (!playing || url != s_local_music_url || !prev) {
            ++s_output_query;
            s_local_music_output = false;
            s_music_hold_until = playing ? esp_timer_get_time() + 1500000 : 0;
        }
        if (s_lookup_until) {
            s_lookup_until = 0;
            s_music_lookup = 0;
            s_lookup_title.clear();
            title_changed = true;
        }
        if (s_local_music_title != title) {
            s_local_music_title = title;
            title_changed = true;
        }
        if (!url.empty()) {
            s_local_music_url = url;
        } else if (!playing && !paused) {
            s_local_music_url.clear();
        }
    }
    if (playing != prev || title_changed) {
        ai_agents_refresh_bt_emote_banner();
    }
    if (playing) {
        ++s_post_music_afe_flush_gen;
        refresh_local_music_output();
    } else if (prev) {
        schedule_post_music_afe_flush();
    }
}

void AI_Agents::process_bt_speaker_events()
{
    if (AudioPlaybackHelper::is_available()) {
        static std::atomic<bool> s_playback_was_playing{false};
        auto playback = AudioPlaybackHelper::subscribe_event(AudioPlaybackHelper::EventId::PlayStateChanged,
            [](const std::string &, const std::string &state) {
                const bool now_playing = (state == "Playing");
                const bool was_playing = s_playback_was_playing.exchange(now_playing, std::memory_order_acq_rel);
                if (now_playing) {
                    ++s_post_music_afe_flush_gen;
                    if (watch_audio::playback_focus.held()) {
                        watch_audio::dirty.store(true);
                        watch_audio::retry_focus();
                    }
                } else if (was_playing) {
                    schedule_post_music_afe_flush();
                }
                refresh_local_music_output();
            });
        if (playback.connected()) service_connections_.push_back(std::move(playback));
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
        if (playing) {
            ++s_post_music_afe_flush_gen;
        } else if (prev_playing) {
            schedule_post_music_afe_flush();
        }
        bool title_changed = false;
        {
            std::lock_guard<std::mutex> lock(s_bt_music_mu);
            if (s_bt_music_title != st.metadata.title) {
                s_bt_music_title = st.metadata.title;
                title_changed = true;
            }
            if (s_bt_music_artist != st.metadata.artist) {
                s_bt_music_artist = st.metadata.artist;
                title_changed = true;
            }
        }
        if (playing && watch_audio::playback_focus.held()) {
            watch_audio::dirty.store(true);
            watch_audio::retry_focus();
            return;
        }
        if (playing) {
            if (!watch_audio::bt_paused.load() && (!prev_playing || title_changed)) {
                ai_agents_refresh_bt_emote_banner();
            }
            if (!prev_playing && !watch_audio::bt_paused.load()) {
                Display::get_instance().send_display_task([]() {
                    auto &display = Display::get_instance();
                    if (display.current_screen_name() == "Emote" &&
                        !WifiProvisioning::get_instance().setup_open() && !watch_intercom::foreground_call() &&
                        !watch_intercom::monitor_page_visible()) {
                        display.trigger_ui_action("OpenMusic");
                    }
                });
            }
        } else if (prev_playing && !watch_audio::bt_paused.load()) {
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
            ++watch_audio::bt_generation;
            watch_audio::bt_paused.store(false);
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
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "@link/同步时间中"
            );
            break;
        case AgentHelper::GeneralAction::Activate:
            if (!s_agent_activated_once.load(std::memory_order_acquire)) {
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "winking");
            }
            break;
        case AgentHelper::GeneralAction::Start:
            reset_voice_turn();
            s_last_start_us.store(esp_timer_get_time());
            s_agent_awake.store(false, std::memory_order_release);
            watch_audio::set_owner(watch_audio::AudioOwner::Voice, false);
            s_agent_speaking.store(false, std::memory_order_release);
            s_has_voice_caption.store(false, std::memory_order_release);
            is_listening_ = false;
            is_speaking_ = false;
            is_sleeping_ = false;
            is_suspended_ = false;
            is_stopped_ = false;
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "@link/启动小智中"
            );
            break;
        case AgentHelper::GeneralAction::Sleep: {
            reset_voice_turn();
            is_sleeping_ = true;
            is_listening_ = false;
            is_speaking_ = false;
            s_agent_awake.store(false, std::memory_order_release);
            watch_audio::set_owner(watch_audio::AudioOwner::Voice, false);
            s_agent_speaking.store(false, std::memory_order_release);
            s_has_voice_caption.store(false, std::memory_order_release);
            if (!s_cam_voice_active.load(std::memory_order_acquire)) {
                status_led::set(status_led::Source::VoiceListening, false);
            }
            status_led::set(status_led::Source::VoiceSpeaking, false);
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
            reset_voice_turn();
            /* Allow conversation on Emote, and optionally on NetEase/Music when music_voice_wake is enabled.
             * Push the agent back to sleep on other screens instead of suspending it: suspend destroys and
             * resume rebuilds the audio pipeline, which is slow and churns PSRAM. */
            if (s_wake_word_flashing.load(std::memory_order_acquire) ||
                !s_conversation_enabled.load() || watch_audio::high_priority()) {
                BROOKESIA_LOGW("Ignoring wake-up: conversation disabled on this page");
                AgentHelper::call_function_async(
                    AgentHelper::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep)
                );
                if (!s_wake_word_flashing.load(std::memory_order_acquire)) {
                    Display::get_instance().post_backend_task([]() {
                        if (!s_wake_word_flashing.load(std::memory_order_acquire)) {
                            esp_brookesia::hal::AudioDevice::get_instance().reset_afe_wakeup(false);
                        }
                    });
                }
                break;
            }
            /* Ignore spurious AFE detection right after boot, or shortly after an auto-restart.
             * Never suppress explicit button-triggered camera voice shutter or voice search. */
            if (!s_cam_voice_active.load(std::memory_order_acquire) &&
                !s_voice_search_active.load(std::memory_order_acquire)) {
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
            s_cam_voice_sleep_sent.store(false, std::memory_order_release);
            s_hold_emoji_after_navigation.store(false);
            {
                std::lock_guard lock(s_voice_music_mutex);
            }
            s_agent_awake.store(true, std::memory_order_release);
            watch_audio::set_owner(watch_audio::AudioOwner::Voice, true);
            Display::get_instance().wake_screen("voice_wake");
            if (!s_cam_voice_active.load(std::memory_order_acquire) &&
                !s_voice_search_active.load(std::memory_order_acquire)) {
                Display::get_instance().return_to_emote_for_voice();
            }
            expression::Emote::get_instance().set_music_active(false);
            s_has_voice_caption.store(false, std::memory_order_release);
            s_emote_banner.store(EmoteBanner::None);
            is_sleeping_ = false;
            is_speaking_ = false;
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "唤醒中"
            );
            break;
        case AgentHelper::GeneralAction::Stop:
            reset_voice_turn();
            s_agent_started.store(false);
            s_pending_agent_restart.store(false);
            is_stopped_ = true;
            is_listening_ = false;
            is_speaking_ = false;
            s_agent_awake.store(false, std::memory_order_release);
            watch_audio::set_owner(watch_audio::AudioOwner::Voice, false);
            s_agent_speaking.store(false, std::memory_order_release);
            s_has_voice_caption.store(false, std::memory_order_release);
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
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "@link/时间已同步"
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
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "@link/小智已激活"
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
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "@link/小智已就绪"
            );
            s_boot_ready_us.store(esp_timer_get_time());
            ai_agents_sleep_after_navigation();
            break;
        }
        case AgentHelper::GeneralEvent::Awake: {
            if (watch_audio::high_priority()) {
                (void)AgentHelper::call_function_async(AgentHelper::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
                break;
            }
            watch_audio::set_owner(watch_audio::AudioOwner::Voice, true);
            Display::get_instance().wake_screen("voice_awake");
            ESP_LOGI("VoCatVoice", "Awake");
            is_sleeping_ = false;
            is_listening_ = true;
            is_speaking_ = false;
            s_agent_awake.store(true, std::memory_order_release);
            s_cam_voice_sleep_sent.store(false, std::memory_order_release);
            status_led::set(status_led::Source::VoiceSpeaking, false);
            status_led::set(status_led::Source::VoiceListening, true);
            expression::Emote::get_instance().set_music_active(false);
            s_has_voice_caption.store(false, std::memory_order_release);
            s_emote_banner.store(EmoteBanner::None);
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "neutral");
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "我在听"
            );
            break;
        }
        case AgentHelper::GeneralEvent::Slept: {
            ESP_LOGI("VoCatVoice", "Slept");
            reset_voice_turn();
            is_sleeping_ = true;
            is_listening_ = false;
            is_speaking_ = false;
            s_agent_awake.store(false, std::memory_order_release);
            watch_audio::set_owner(watch_audio::AudioOwner::Voice, false);
            s_agent_speaking.store(false, std::memory_order_release);
            // Reset underlying GMF AFE wakeup state machine + flush stale ringbuffer
            // so an immediate subsequent wake-word is never swallowed by stale ST_WAKEUP/last_event.
            if (!s_wake_word_flashing.load(std::memory_order_acquire)) {
                Display::get_instance().post_backend_task([]() {
                    if (!s_wake_word_flashing.load(std::memory_order_acquire) &&
                        !s_agent_awake.load(std::memory_order_acquire) &&
                        !s_cam_voice_active.load(std::memory_order_acquire) &&
                        !s_voice_search_active.load(std::memory_order_acquire)) {
                        esp_brookesia::hal::AudioDevice::get_instance().reset_afe_wakeup(true);
                    }
                });
            }
            {
                std::lock_guard lock(s_voice_music_mutex);
            }
            status_led::set(status_led::Source::VoiceSpeaking, false);
            if (s_cam_voice_active.load(std::memory_order_acquire)) {
                uint32_t sid = 0;
                bool expired = false;
                std::function<void(const std::string &)> err_cb;
                {
                    std::lock_guard lock(s_cam_voice_mu);
                    sid = s_cam_voice_session_id;
                    expired = (esp_timer_get_time() >= s_cam_voice_deadline_us) ||
                              (Display::get_instance().current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera));
                    if (expired) {
                        s_cam_voice_active.store(false, std::memory_order_release);
                        err_cb.swap(s_cam_voice_on_err);
                        s_cam_voice_on_cmd = {};
                    }
                }
                if (expired) {
                    status_led::set(status_led::Source::VoiceListening, false);
                    ai_agents_set_conversation_enabled(false);
                    if (err_cb) err_cb("语音快门已自动关闭");
                } else if (auto scheduler = GeneralServices::get_instance().task_scheduler()) {
                    scheduler->post_delayed([sid]() {
                        {
                            std::lock_guard lock(s_cam_voice_mu);
                            if (!s_cam_voice_active.load(std::memory_order_acquire) || sid != s_cam_voice_session_id) return;
                        }
                        if (Display::get_instance().current_screen_name() != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera)) {
                            ai_agents_stop_camera_voice_shutter();
                            return;
                        }
                        ai_agents_set_conversation_enabled(true);
                        (void)AgentHelper::call_function_async(
                            AgentHelper::FunctionId::TriggerGeneralAction,
                            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::WakeUp));
                    }, 350);
                }
                break;
            }
            status_led::set(status_led::Source::VoiceListening, false);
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
            s_has_voice_caption.store(false, std::memory_order_release);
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
            launch_voice_music();
            break;
        }
        case AgentHelper::GeneralEvent::Stopped: {
            s_agent_started.store(false);
            reset_voice_turn();
            is_stopped_ = true;
            is_listening_ = false;
            is_speaking_ = false;
            s_agent_awake.store(false, std::memory_order_release);
            watch_audio::set_owner(watch_audio::AudioOwner::Voice, false);
            s_agent_speaking.store(false, std::memory_order_release);
            status_led::set(status_led::Source::VoiceListening, false);
            status_led::set(status_led::Source::VoiceSpeaking, false);
            if (s_cam_voice_active.load(std::memory_order_acquire)) {
                std::function<void(const std::string &)> err_cb;
                {
                    std::lock_guard lock(s_cam_voice_mu);
                    s_cam_voice_active.store(false, std::memory_order_release);
                    err_cb.swap(s_cam_voice_on_err);
                    s_cam_voice_on_cmd = {};
                }
                if (err_cb) err_cb("小智连接中断");
            }
            if (s_voice_search_active.load(std::memory_order_acquire)) {
                finish_voice_search_internal(0, "", "小智连接中断，请重试", false);
            }
            s_has_voice_caption.store(false, std::memory_order_release);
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

        if (is_speaking && s_cam_voice_active.load(std::memory_order_acquire)) {
            /* Silent camera voice shutter: suppress unsolicited XiaoZhi TTS and re-arm listening via Slept. */
            if (!s_cam_voice_sleep_sent.exchange(true, std::memory_order_acq_rel)) {
                (void)AgentHelper::call_function_async(AgentHelper::FunctionId::InterruptSpeaking);
                (void)AgentHelper::call_function_async(
                    AgentHelper::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
            }
            return;
        }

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
            status_led::set(status_led::Source::VoiceListening, false);
            status_led::set(status_led::Source::VoiceSpeaking, true);
            if (!s_has_voice_caption.load(std::memory_order_acquire)) {
                EmoteHelper::call_function_async(
                    EmoteHelper::FunctionId::SetEventMessage,
                    BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::Speak)
                );
            }
        } else {
            is_speaking_ = false;
            status_led::set(status_led::Source::VoiceSpeaking, false);
            s_has_voice_caption.store(false, std::memory_order_release);
            if (voice_end_queued() || schedule_voice_handoff(0)) {
                is_listening_ = false;
                status_led::set(status_led::Source::VoiceListening, false);
                EmoteHelper::call_function_async(EmoteHelper::FunctionId::HideEventMessage);
            } else if (s_agent_awake.load(std::memory_order_acquire) && !is_inactive()) {
                is_listening_ = true;
                status_led::set(status_led::Source::VoiceListening, true);
                EmoteHelper::call_function_async(
                    EmoteHelper::FunctionId::SetEventMessage,
                    BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "我在听"
                );
            } else if (!is_listening()) {
                status_led::set(status_led::Source::VoiceListening, false);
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
            status_led::set(status_led::Source::VoiceListening, true);
            s_has_voice_caption.store(false, std::memory_order_release);
            EmoteHelper::call_function_async(
                EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "我在听"
            );
        } else {
            is_listening_ = false;
            if (!s_cam_voice_active.load(std::memory_order_acquire)) {
                status_led::set(status_led::Source::VoiceListening, false);
            }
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

        BROOKESIA_LOGI("Agent caption received (%1% bytes)", text.size());

        if (s_cam_voice_active.load(std::memory_order_acquire)) {
            if (!s_cam_voice_sleep_sent.exchange(true, std::memory_order_acq_rel)) {
                (void)AgentHelper::call_function_async(AgentHelper::FunctionId::InterruptSpeaking);
                (void)AgentHelper::call_function_async(
                    AgentHelper::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
            }
            return;
        }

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

        const std::string display_text = translate_agent_speaking_text(text);
        if (display_text.empty() || !s_agent_awake.load(std::memory_order_acquire)) return;
        s_has_voice_caption.store(true, std::memory_order_release);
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

        BROOKESIA_LOGI("User caption received (%1% bytes)", text.size());

        const bool cam_voice_now = s_cam_voice_active.load(std::memory_order_acquire);
        if (cam_voice_now) {
            const int cmd = ai_agents_detect_camera_voice_command(text);
            ESP_LOGI("CamVoice", "ASR='%s' -> cmd=%d", text.c_str(), cmd);
            if (cmd != 0) {
                std::function<void(bool)> cmd_cb;
                {
                    std::lock_guard lock(s_cam_voice_mu);
                    if (s_cam_voice_active.exchange(false, std::memory_order_acq_rel)) {
                        ++s_cam_voice_session_id;
                        cmd_cb.swap(s_cam_voice_on_cmd);
                        s_cam_voice_on_err = {};
                    }
                }
                status_led::set(status_led::Source::VoiceListening, false);
                s_cam_voice_suppress_until_us.store(esp_timer_get_time() + 6000000LL, std::memory_order_release);
                s_cam_voice_sleep_sent.store(true, std::memory_order_release);
                ai_agents_set_conversation_enabled(false);
                (void)AgentHelper::call_function_async(AgentHelper::FunctionId::InterruptSpeaking);
                (void)AgentHelper::call_function_async(
                    AgentHelper::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep));
                if (cmd_cb) cmd_cb(cmd == 2);
            } else {
                /* Unrelated speech: extend deadline if user is talking, silence any XiaoZhi reply. */
                std::lock_guard lock(s_cam_voice_mu);
                s_cam_voice_deadline_us = esp_timer_get_time() + 90LL * 1000000LL;
            }
            return;
        }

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

        // ASR may precede the speaking-state event by only a few milliseconds.
        // Keep the user's line until a real reply replaces it. An empty TTS
        // start only sets the speaking status, it has no caption of its own.
        if (text.find_first_not_of(" \t\r\n") == std::string::npos ||
            !s_agent_awake.load(std::memory_order_acquire)) return;
        s_has_voice_caption.store(true, std::memory_order_release);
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

                if (connect_ap_info.ssid.empty() || !s_wifi_connecting_banner.load(std::memory_order_acquire) ||
                        ai_agents_is_any_music_playing()) {
                    return;
                }
                auto emote_message = "正在连接" + connect_ap_info.ssid;
                auto set_emote_result = EmoteHelper::call_function_async(
                                            EmoteHelper::FunctionId::SetEventMessage,
                                            BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "@link/" + emote_message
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
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "@link/" + emote_message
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
            if (!ai_agents_is_any_music_playing()) {
                emote_message = "WiFi已连接";
            }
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
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System), "@link/" + emote_message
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
                std::string("@link/检测WiFi中")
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
            .description = "仅开相机预览。拍照用Camera.TakePhoto，看画面用Camera.Inspect。",
            .require_scheduler = false,
        },
        .callback = camera_open_callback,
    };
    mcp_utils::CustomTool camera_close_tool = {
        .schema = {
            .name = CAMERA_CLOSE_TOOL_NAME,
            .description = "关相机回表情页。",
            .require_scheduler = false,
        },
        .callback = camera_close_callback,
    };
    mcp_utils::CustomTool camera_take_photo_tool = {
        .schema = {
            .name = CAMERA_TAKE_PHOTO_TOOL_NAME,
            .description = "拍照保存并送识图，最后回表情页。仅要求只保存不识图时设SaveOnly=true。",
            .parameters = {
                {
                    .name = CAMERA_TOOL_PARAM_QUESTION,
                    .description = "可选识图问题。",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string()),
                },
                {
                    .name = "SaveOnly",
                    .description = "true仅保存。",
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
            .description = "看看我在干什么/镜头前有什么：拍一帧识图并回表情页(不保存相册)。",
            .parameters = {{
                .name = CAMERA_TOOL_PARAM_QUESTION,
                .description = "识图问题。",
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

static bool wait_for_camera_ui_ready(std::string &error_message, uint32_t extra_ms = 0)
{
    const int64_t deadline_us = esp_timer_get_time() + (CAMERA_UI_READY_TIMEOUT_MS + extra_ms) * 1000LL;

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
    camera_capture::release_hd_snapshot(rgb_buf);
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
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
    // Starting the Camera screen ends the legacy preview under camera_mutex.
    // Keep that lock available to the capture worker while waiting for a frame.
    std::lock_guard<std::mutex> lock(camera_mcp_mutex);

    std::string active_app;
    std::string error_message;
    if (!Display::get_instance().open_app("camera", active_app, error_message, true, {}, true)) {
        BROOKESIA_LOGE("Failed to open Camera screen: %1%", error_message);
        return make_camera_error_result(error_message);
    }

    const bool ready = wait_for_camera_ui_ready(error_message, 2000);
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
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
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

    storage::PhotoSaveResult save_res{};
    bool saved = false;
    if (save) {
        save_res = storage::save_photo_ex(frame_data.data(), frame_data.size());
        saved = (save_res.status == storage::PhotoSaveStatus::SavedSd ||
                 save_res.status == storage::PhotoSaveStatus::SavedFlash);
        if (saved) {
            Display::get_instance().refresh_storage_screens(true);
            ESP_LOGI("VoCatCamera", "MCP photo saved (%u bytes, %lld ms, flash=%d)",
                     static_cast<unsigned>(frame_data.size()), (esp_timer_get_time() - started_us) / 1000,
                     save_res.status == storage::PhotoSaveStatus::SavedFlash ? 1 : 0);
        }
    }
    if (!send) {
        if (!saved) {
            if (save_res.status == storage::PhotoSaveStatus::FlashLimitReached) {
                const bool bad_fs = storage::sd_unsupported_fs();
                show_emote_system_hint(bad_fs ? "仅支持FAT32格式SD卡" : "无SD卡限存3张，请插FAT32卡");
                return make_camera_error_result(bad_fs
                    ? "检测到SD卡格式不支持，请格式化为FAT32后再拍照"
                    : "未插SD卡，本机最多只能存3张照片，请插入FAT32格式SD卡");
            }
            if (save_res.status == storage::PhotoSaveStatus::NoSpace) {
                show_emote_system_hint(storage::sd_ready() ? "SD卡空间不足" : "本机空间不足，请插FAT32卡");
                return make_camera_error_result(storage::sd_ready() ? "SD卡空间不足，无法保存照片" : "本机存储空间不足，请插入FAT32格式SD卡");
            }
            return make_camera_error_result("照片保存失败，请检查可用空间");
        }
        if (save_res.status == storage::PhotoSaveStatus::SavedFlash) {
            char hint[48];
            snprintf(hint, sizeof(hint), "无SD卡 已存本机(%u/%u)",
                     static_cast<unsigned>(save_res.flash_count),
                     static_cast<unsigned>(storage::kMaxFlashPhotos));
            show_emote_system_hint(hint);
            return service::FunctionResult{
                .success = true,
                .data = service::FunctionValue(std::string("未插SD卡，已拍照并暂存到本机相册（") +
                                               std::to_string(save_res.flash_count) + "/" +
                                               std::to_string(storage::kMaxFlashPhotos) + "张）"),
            };
        }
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
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
    const auto it = params.find("SaveOnly");
    const auto *save_only = it != params.end() ? std::get_if<bool>(&it->second) : nullptr;
    return capture_camera_photo(true, !(save_only && *save_only), get_camera_question(params));
}

static service::FunctionResult camera_inspect_callback(service::FunctionParameterMap &&params)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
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
        {"default_music_app", watch_config::music_app_label(watch_config::get().default_music_app)},
    };
}

static service::FunctionResult app_open_callback(service::FunctionParameterMap &&params)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
    std::string app_id = get_string_param(params, "app_id");
    const std::string low_id = to_lower_ascii(app_id);
    if (low_id == "播放器" || low_id == "音乐播放器" || low_id == "music_player" || low_id == "musicplayer") {
        app_id = watch_config::get().default_music_app == watch_config::MusicApp::Netease ? "netease" : "music";
    }
    std::string active_app;
    std::string error;
    if (!Display::get_instance().open_app(app_id, active_app, error, true, {}, true)) {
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
    if (app == "netease" || app == "cloudmusic" || app == "网易云" || app == "网易云音乐" || app == "网易") {
        return App::Netease;
    }
    if (app == "music" || app == "local_music" || app == "音乐" || app == "普通音乐" || app == "本地音乐") {
        return App::Music;
    }
    return watch_config::get().default_music_app;
}

static service::FunctionResult ask_music_app()
{
    return music_json({{"status", "choose_player"},
                       {"next_step", "请问用户将「音乐」还是「网易云」设为默认。用户选了才调用 Music.Preferences 保存，再重试原请求。"}});
}

static std::optional<watch_config::MusicApp> parse_music_app_preference(const std::string &raw)
{
    using App = watch_config::MusicApp;
    const std::string name = to_lower_ascii(raw);
    if (name == "netease" || name == "cloudmusic" || name == "网易云" || name == "网易云音乐" || name == "网易") {
        return App::Netease;
    }
    if (name == "music" || name == "local_music" || name == "音乐" || name == "原音乐" ||
        name == "普通音乐" || name == "本地音乐") {
        return App::Music;
    }
    if (name == "unset" || name == "none" || name == "clear" || name == "清除" || name == "重置" || name == "无") {
        return App::Unset;
    }
    return std::nullopt;
}

static service::FunctionResult music_preferences_callback(service::FunctionParameterMap &&params)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
    const auto raw = get_string_param(params, "app");
    if (!raw.empty()) {
        const auto parsed = parse_music_app_preference(raw);
        if (!parsed) return make_camera_error_result("播放器选项无效，请使用 music、netease 或 unset");
        const auto app = *parsed;
        if (!watch_config::update_and_save([app](watch_config::Config &cfg) { cfg.default_music_app = app; })) {
            return make_camera_error_result("无法保存默认播放器");
        }
        end_voice_after_single_turn();
        return music_json({
            {"ok", true},
            {"player", watch_config::music_app_label(watch_config::get().default_music_app)},
            {"next_step", "默认播放器已保存。若无需继续播歌，本轮由设备自动结束，只简短确认一次，不要重复，不要再调用 Conversation.End。"},
        });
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
        if (!Display::get_instance().run_netease(std::move(action), true)) show_emote_system_hint("无法打开网易云");
    });
}

static inline std::mutex s_netease_results_mu;
static std::vector<ScreenNetease::OnlineSong> s_netease_results;
static std::string s_netease_results_owner;
static int64_t s_netease_results_generation = -1;

// Run blocking HTTPS music calls on the 10 KB BackendWorker stack instead of
// the 6 KB MQTT transport task stack.
template<typename Fn>
static bool run_on_backend_sync(Fn &&fn, uint32_t timeout_ms = 15000)
{
    struct Gate {
        SemaphoreHandle_t done = xSemaphoreCreateBinary();
        ~Gate() { if (done) vSemaphoreDelete(done); }
    };
    auto gate = std::make_shared<Gate>();
    if (!gate->done) return false;
    auto shared_fn = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
    if (!Display::get_instance().post_backend_task([gate, shared_fn]() {
            (*shared_fn)();
            xSemaphoreGive(gate->done);
        })) {
        return false;
    }
    return xSemaphoreTake(gate->done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

static std::vector<ScreenNetease::OnlineSong> query_netease_catalog_bg(
    const std::string &query, std::string &error, int offset = 0, int64_t anchor = 0,
    int *page_offset = nullptr, int *total = nullptr)
{
    struct State {
        std::vector<ScreenNetease::OnlineSong> songs;
        std::string err;
        int po = 0;
        int tot = 0;
    };
    auto st = std::make_shared<State>();
    const bool finished = run_on_backend_sync([st, query, offset, anchor]() {
        st->songs = ScreenNetease::query_catalog(query, st->err, offset, anchor, &st->po, &st->tot);
    }, 15000);
    if (!finished) {
        error = "网易云请求超时";
        return {};
    }
    error = std::move(st->err);
    if (page_offset) *page_offset = st->po;
    if (total) *total = st->tot;
    return std::move(st->songs);
}

static media::SearchResponse search_music_bg(const std::string &query, const std::string &source)
{
    auto st = std::make_shared<media::SearchResponse>();
    const bool finished = run_on_backend_sync([st, query, source]() {
        *st = media::MusicSession::get_instance().search_sync(query, source);
    }, 15000);
    if (!finished) {
        media::SearchResponse timeout_resp{};
        timeout_resp.error = "音乐搜索超时，请重试";
        return timeout_resp;
    }
    return std::move(*st);
}

static service::FunctionResult show_mcp_music_search(const std::string &query, const std::string &source,
        bool local_miss = false, watch_config::MusicApp app = watch_config::MusicApp::Music)
{
    if (query.empty()) return make_camera_error_result("请输入歌名或歌手");
    const std::string player_label = watch_config::music_app_label(app);
    if (app == watch_config::MusicApp::Netease && source != "local") {
        show_emote_system_hint(local_miss ? "本地未找到，正在搜网易云" : "网易云搜歌中");
        const auto binding = watch_cloud::CloudClient::get_instance().snapshot();
        std::string error;
        auto songs = query_netease_catalog_bg(query, error);
        if (!error.empty()) return make_camera_error_result(error);
        if (songs.empty()) return make_camera_error_result("网易云未搜到相关歌曲");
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
        {
            std::lock_guard lock(s_voice_music_mutex);
            s_music_reply.arm();
        }
        return music_json({{"ok", true}, {"action", "open_search_results"}, {"auto_play", false},
                           {"player", player_label}, {"candidates", std::move(choices)},
                           {"next_step", local_miss
                               ? "本地没有这首歌，已用网易云打开搜索结果页（未自动播放，请在屏幕点击播放）。本轮由设备自动结束，只简短说一句已打开搜索结果，不要说正在播放，不要重复，不要再调工具。"
                               : "已用网易云打开搜索结果页（未自动播放，请在屏幕点击播放）。本轮由设备自动结束，只简短说一句已打开搜索结果，不要说正在播放，不要重复，不要再调工具。"}});
    }
    show_emote_system_hint(local_miss ? "本地未找到，正在搜索在线曲库" : "搜索音乐中");
    const auto sr = search_music_bg(query, source);
    ESP_LOGI("VoCatMusic", "MCP search: %s (%u results)", sr.ok ? "ok" : "failed",
             static_cast<unsigned>(sr.candidates.size()));
    const bool open_online_page =
        sr.ok && !sr.candidates.empty() &&
        (source == "online" || sr.candidates.front().source == media::MusicSource::Online);
    if (open_online_page) {
        ai_agents_invalidate_music_resume();
        {
            std::lock_guard lock(s_voice_music_mutex);
            s_voice_music = VoiceMusicRequest{
                .track_id = sr.candidates.front().track_id,
                .query = query,
                .source = source,
                .open_search_result = true,
                .search_error = sr.error,
            };
            s_music_reply.arm();
        }
        end_voice_after_page_reply();
    }
    boost::json::array cands;
    for (const auto &c : sr.candidates) {
        cands.push_back(track_to_json(c));
    }
    boost::json::object resp{
        {"ok", sr.ok},
        {"action", open_online_page ? "open_search_results" : "search"},
        {"auto_play", false},
        {"player", player_label},
        {"request_id", static_cast<int64_t>(sr.request_id)},
        {"candidates", std::move(cands)},
        {"error", sr.error},
    };
    if (open_online_page) {
        resp["next_step"] = local_miss
            ? "本地没有这首歌，已打开在线搜索结果页（未自动播放，请在屏幕点击播放）。本轮由设备自动结束，只简短说一句已打开搜索结果，不要说正在播放，不要重复，不要再调工具。"
            : "已打开在线搜索结果页（未自动播放，请在屏幕点击播放）。本轮由设备自动结束，只简短说一句已打开搜索结果，不要说正在播放，不要重复，不要再调工具。";
    }
    return service::FunctionResult{
        .success = sr.ok,
        .error_message = sr.ok ? std::string{} : sr.error,
        .data = service::FunctionValue(boost::json::serialize(resp)),
    };
}

static service::FunctionResult music_search_callback(service::FunctionParameterMap &&params)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
    const std::string query = get_string_param(params, "query");
    if (s_voice_search_active.load(std::memory_order_acquire) && !query.empty()) {
        finish_voice_search_internal(0, query, "", true);
        return service::FunctionResult{
            .success = true,
            .data = service::FunctionValue(std::string("已按设备搜歌接口跳转至搜索结果页")),
        };
    }
    if (!s_last_voice_search_is_memo.load(std::memory_order_acquire) &&
        (esp_timer_get_time() - s_last_voice_search_finish_us.load(std::memory_order_acquire)) < 4000000LL) {
        const auto cur_scr = Display::get_instance().current_screen_name();
        if (cur_scr == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music) ||
            cur_scr == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease)) {
            return service::FunctionResult{
                .success = true,
                .data = service::FunctionValue(std::string("已按设备搜歌接口跳转至搜索结果页")),
            };
        }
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
    if (!storage::sd_ready()) return make_camera_error_result(storage::sd_unavailable_message());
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

static const char *const kMusicConfirm =
    "已安排播放，本轮由设备自动结束，不要再调用任何工具，包括 Conversation.End。"
    "若尚未确认，只回复一次“好，正在为你播放。”，已确认则不要重复。";

static service::FunctionResult queued_music_reply()
{
    std::lock_guard lock(s_voice_music_mutex);
    if (s_voice_music) {
        s_voice_music->announce_play = true;
        s_music_reply.arm();
    }
    return {.success = true, .data = service::FunctionValue(std::string(kMusicConfirm))};
}

static int64_t identify_netease_download(const media::TrackItem &item)
{
    if (const auto id = media::netease_cache::download_song_id(item.url); id > 0) return id;
    std::string error;
    const auto candidates = query_netease_catalog_bg(item.title, error);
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
                songs = query_netease_catalog_bg({}, error, 0, known_id, &liked_offset, &liked_total);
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
            return queued_music_reply();
        }
    } else if (favorites) {
        songs = query_netease_catalog_bg({}, error, 0, 0, &liked_offset, &liked_total);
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
        return show_mcp_music_search(query, "online", false, watch_config::MusicApp::Netease);
    } else {
        if (!queue_netease_voice([](ScreenNetease &screen) { screen.resume_voice_player(); })) {
            return make_camera_error_result("播放器忙，请重试");
        }
        return queued_music_reply();
    }
    if (!queue_netease_voice([song = std::move(chosen), queue = std::move(songs), favorites, liked_offset, liked_total,
                             url = local ? local->url : std::string{}](ScreenNetease &screen) mutable {
            screen.play_voice_online(std::move(song), std::move(queue), favorites, std::move(url),
                                     liked_offset, liked_total);
        })) return make_camera_error_result("播放器忙，请重试");
    return queued_music_reply();
}

static service::FunctionResult music_play_callback(service::FunctionParameterMap &&params)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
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
    if (!s_last_voice_search_is_memo.load(std::memory_order_acquire) &&
        (esp_timer_get_time() - s_last_voice_search_finish_us.load(std::memory_order_acquire)) < 4000000LL) {
        const auto cur_scr = Display::get_instance().current_screen_name();
        if (cur_scr == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music) ||
            cur_scr == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease)) {
            return service::FunctionResult{
                .success = true,
                .data = service::FunctionValue(std::string("已按设备搜歌接口跳转至搜索结果页")),
            };
        }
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
            if (request.source == "local") {
                const auto tracks = music.cached_local_tracks();
                if (tracks.empty()) return make_camera_error_result(local.error);
                auto review = local_music_page(tracks, 0);
                review["status"] = "review_local";
                review["query"] = request.query;
                review["next_step"] = "检查曲库歌名、歌手、谐音和简称。明确唯一则再次调用 Music.Play 并传 track_id，多个合理则询问，确无匹配则说明本地未找到。";
                return {.success = true, .data = service::FunctionValue(boost::json::serialize(review))};
            }
            // Local library has no match: search directly with the default player and open results page.
            return show_mcp_music_search(request.query, "online", true, app);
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
    if (request.track_id.empty() && !request.query.empty() && request.source == "online") {
        return show_mcp_music_search(request.query, "online", false, app);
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
    return queued_music_reply();
}

static service::FunctionResult music_control_callback(service::FunctionParameterMap &&params)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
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
            return queued_music_reply();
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
        end_voice_after_single_turn();
        return {.success = true, .data = service::FunctionValue(std::string("已提交进度调整"))};
    }
    const auto res = media::MusicSession::get_instance().control(low_act);
    if (res.ok) {
        if (low_act == "pause") show_emote_system_hint("已暂停播放");
        else if (low_act == "stop") show_emote_system_hint("已停止播放");
        else if (low_act == "next") show_emote_system_hint("切换下一首");
        else if (low_act == "prev" || low_act == "previous") show_emote_system_hint("切换上一首");
        end_voice_after_single_turn();
    }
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
        if (track_id.empty() && !query.empty()) songs = query_netease_catalog_bg(query, error);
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
        const auto search = search_music_bg(query, "online");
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
    end_voice_after_single_turn();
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
    if (ok) end_voice_after_single_turn();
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
    const bool battery_valid = batt.valid && batt.percent >= 0 && batt.percent <= 100;
    const auto &audio = GeneralServices::get_instance();
    const auto brightness = DisplayHelper::call_function_sync<double>(
        DisplayHelper::FunctionId::GetBacklightBrightness, double(Display::get_instance().output_id()));
    wifi_ap_record_t ap{};
    const bool wifi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    const auto cfg = watch_config::get();
    return mcp_object({
        {"ok", true}, {"version", watch_config::firmware_version()},
        {"wifi_online", wifi}, {"cloud_online", cloud.connected}, {"cloud_bound", cloud.bound},
        {"cloud_unbind_pending", cloud.unbind_pending}, {"xiaozhi_state", cloud.xiaozhi_state},
        {"ota_channel", cloud.ota_channel}, {"ota_latest", cloud.latest_version}, {"ota_progress", cloud.ota_progress},
        {"sd_available", storage::sd_ready()}, {"storage_free_kib", storage::free_kb()},
        {"storage_total_kib", storage::total_kb()}, {"battery_valid", battery_valid},
        {"battery_percent", battery_valid ? batt.percent : -1}, {"charging", battery_valid && batt.charging},
        {"volume", audio.user_volume(-1)}, {"muted", audio.is_muted()}, {"brightness", brightness.value_or(-1)},
        {"music_key_configured", watch_config::has_music_api_key()},
        {"default_music_app", watch_config::music_app_label(cfg.default_music_app)},
        {"weather_key_configured", watch_config::has_caiyun_token()},
        {"camera_voice_shutter", cfg.camera_voice_shutter},
        {"status_led_enabled", cfg.status_led_enabled},
        {"power_saver", watch_config::power_saver()},
        {"woodfish_muted", cfg.woodfish_muted},
        {"ui_theme", cfg.ui_theme},
        {"wheel_title", cfg.wheel_title},
        {"wheel_options", cfg.wheel_options},
        {"game_total_plays", static_cast<int64_t>(watch_game::total_plays())},
    });
}

static service::FunctionResult device_control_callback(service::FunctionParameterMap &&params)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
    const std::string action = get_string_param(params, "action");
    const double requested = get_number_param(params, "value", -101);
    if (action == "check_update") {
        watch_cloud::CloudClient::get_instance().check_ota_async();
        end_voice_after_single_turn();
        return mcp_object({{"ok", true}, {"state", "checking"}});
    }
    if (action == "camera_voice_shutter" || action == "status_led" ||
        action == "power_saver" || action == "woodfish_mute") {
        if (requested != 0 && requested != 1) {
            return make_camera_error_result("开关值必须是 0 或 1");
        }
        const bool en = (requested == 1);
        if (action == "camera_voice_shutter") {
            watch_config::update_and_save([en](watch_config::Config &c) { c.camera_voice_shutter = en; });
            Display::get_instance().refresh_camera_voice_ui();
            end_voice_after_single_turn();
            return mcp_object({{"ok", true}, {"camera_voice_shutter", en},
                               {"reply_hint", en ? "已开启拍照语音，在相机页点顶部麦克风后喊拍照或录像即可倒计时自动拍"
                                                 : "已关闭拍照语音开关"}});
        }
        if (action == "status_led") {
            watch_config::update_and_save([en](watch_config::Config &c) { c.status_led_enabled = en; });
            status_led::set_enabled(en);
            end_voice_after_single_turn();
            return mcp_object({{"ok", true}, {"status_led_enabled", en},
                               {"reply_hint", en ? "已开启头顶绿色状态指示灯" : "已关闭头顶绿色状态指示灯"}});
        }
        if (action == "power_saver") {
            const bool saved = watch_config::update_and_save([en](watch_config::Config &c) { c.power_saver = en; });
            end_voice_after_single_turn();
            if (!saved) return make_camera_error_result("省电模式保存失败，请重试");
            if (watch_config::power_saver() != en) return make_camera_error_result("省电模式已保存，暂未生效");
            return mcp_object({{"ok", true}, {"power_saver", en},
                               {"reply_hint", en ? "已开启省电模式" : "已关闭省电模式"}});
        }
        watch_config::update_and_save([en](watch_config::Config &c) { c.woodfish_muted = en; });
        end_voice_after_single_turn();
        return mcp_object({{"ok", true}, {"woodfish_muted", en},
                           {"reply_hint", en ? "已开启电子木鱼静音" : "已恢复电子木鱼敲击音效"}});
    }
    if (action == "ui_theme") {
        if (!std::isfinite(requested) || requested < 0 || requested > 2 || std::trunc(requested) != requested) {
            return make_camera_error_result("主题编号必须是 0(曜石)、1(夜幕) 或 2(极简)");
        }
        const int idx = static_cast<int>(requested);
        Display::get_instance().send_display_task([idx]() { watch_ui::set_theme(idx, true); });
        static constexpr const char *kNames[3] = {"曜石黑", "夜幕蓝", "极简主题"};
        end_voice_after_single_turn();
        return mcp_object({{"ok", true}, {"ui_theme", idx},
                           {"reply_hint", std::string("已切换到") + kNames[idx]}});
    }
    if (action == "bluetooth" || action == "bluetooth_status") {
        if (action == "bluetooth") {
            if (requested != 0 && requested != 1) return make_camera_error_result("蓝牙开关值必须是 0 或 1");
            const auto changed = BtSpeakerHelper::call_function_sync(
                requested == 1 ? BtSpeakerHelper::FunctionId::Start : BtSpeakerHelper::FunctionId::Stop);
            if (!changed) return make_camera_error_result("蓝牙开关失败");
            const bool en = (requested == 1);
            watch_config::update_and_save([en](watch_config::Config &c) { c.bt_enabled = en; });
            end_voice_after_single_turn();
        }
        const auto state = BtSpeakerHelper::call_function_sync<boost::json::object>(BtSpeakerHelper::FunctionId::GetState);
        if (!state) return make_camera_error_result("蓝牙状态不可用");
        BtSpeakerHelper::State device{};
        if (!BROOKESIA_DESCRIBE_FROM_JSON(state.value(), device)) return make_camera_error_result("蓝牙状态无效");
        return mcp_object({{"ok", true}, {"started", device.is_started}, {"connected", device.is_connected},
                           {"playing", device.is_music_active}});
    }
    auto &audio = GeneralServices::get_instance();
    if (action == "volume_up" || action == "volume_down" || action == "volume" || action == "volume_delta") {
        int delta = 0;
        int raw_target = 0;
        const int before = audio.user_volume(30);
        if (action == "volume_up") {
            delta = 30;
            raw_target = before + delta;
        } else if (action == "volume_down") {
            delta = -30;
            raw_target = before + delta;
        } else {
            if (!std::isfinite(requested) || requested < -100 || requested > 100 || std::trunc(requested) != requested) {
                return make_camera_error_result("设定值超出范围");
            }
            const int value = static_cast<int>(requested);
            if (action == "volume") {
                if (value < 0) return make_camera_error_result("音量范围是 0 到 100");
                raw_target = value;
                delta = value - before;
            } else {
                delta = value;
                raw_target = before + delta;
            }
        }
        const int clamped = std::clamp(raw_target, 0, 100);
        audio.set_user_volume(clamped);
        const int after = audio.user_volume(clamped);
        const char *boundary = "none";
        std::string reply_hint;
        if (before >= 100 && delta > 0) {
            boundary = "max";
            reply_hint = "音量已经是最高100%了，最高就这么大";
        } else if (after >= 100 && (delta > 0 || raw_target >= 100)) {
            boundary = "max";
            reply_hint = "已将音量调到最高100%，最高就这么大";
        } else if (before <= 0 && delta < 0) {
            boundary = "min";
            reply_hint = "音量已经是最低0%了，最低就这么小";
        } else if (after <= 0 && (delta < 0 || raw_target <= 0)) {
            boundary = "min";
            reply_hint = "已将音量调到最低0%，最低就这么小";
        } else {
            reply_hint = "已将音量调到 " + std::to_string(after) + "%";
        }
        end_voice_after_single_turn();
        return mcp_object({{"ok", true}, {"volume", after}, {"before", before},
                           {"boundary", boundary}, {"reply_hint", reply_hint}});
    }
    if (!std::isfinite(requested) || requested < -100 || requested > 100 || std::trunc(requested) != requested) {
        return make_camera_error_result("设定值超出范围");
    }
    const int value = static_cast<int>(requested);
    if (action == "mute" && (value == 0 || value == 1)) {
        audio.set_muted(value != 0);
        end_voice_after_single_turn();
        return mcp_object({{"ok", true}, {"muted", audio.is_muted()}});
    }
    if (action == "brightness" || action == "brightness_delta") {
        if (action == "brightness" && value < 10) return make_camera_error_result("亮度范围是 10 到 100");
        const double output = Display::get_instance().output_id();
        const auto before = DisplayHelper::call_function_sync<double>(DisplayHelper::FunctionId::GetBacklightBrightness, output);
        if (action == "brightness_delta" && !before) return make_camera_error_result("无法读取当前亮度");
        const double prev = before.value_or(50.0);
        const double raw_target = (action == "brightness") ? double(value) : (prev + double(value));
        const double brightness = std::clamp(raw_target, 10.0, 100.0);
        if (!DisplayHelper::call_function_sync(DisplayHelper::FunctionId::SetBacklightBrightness, output, brightness)) {
            return make_camera_error_result("亮度调整失败");
        }
        const int after_i = static_cast<int>(std::lround(brightness));
        const int prev_i = static_cast<int>(std::lround(prev));
        const double delta = raw_target - prev;
        const char *boundary = "none";
        std::string reply_hint;
        if (prev_i >= 100 && delta > 0) {
            boundary = "max";
            reply_hint = "亮度已经是最高100%了，最高就这么亮";
        } else if (after_i >= 100 && (delta > 0 || raw_target >= 100.0)) {
            boundary = "max";
            reply_hint = "已将亮度调到最高100%，最高就这么亮";
        } else if (prev_i <= 10 && delta < 0) {
            boundary = "min";
            reply_hint = "亮度已经是最低10%了，最低就这么暗";
        } else if (after_i <= 10 && (delta < 0 || raw_target <= 10.0)) {
            boundary = "min";
            reply_hint = "已将亮度调到最低10%，最低就这么暗";
        } else {
            reply_hint = "已将亮度调到 " + std::to_string(after_i) + "%";
        }
        end_voice_after_single_turn();
        return mcp_object({{"ok", true}, {"brightness", after_i}, {"before", prev_i},
                           {"boundary", boundary}, {"reply_hint", reply_hint}});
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
        end_voice_after_single_turn();
        return mcp_object({{"ok", true}, {"action", action}});
    }
    const double requested_id = get_number_param(params, "id", 0);
    if (!std::isfinite(requested_id) || requested_id < 1 || requested_id > UINT8_MAX ||
            std::trunc(requested_id) != requested_id) return make_camera_error_result("请先查询具体闹钟编号");
    if (action != "enable" && action != "disable") return make_camera_error_result("不支持的闹钟操作");
    if (!manager.set_enabled(static_cast<uint8_t>(requested_id), action == "enable")) {
        return make_camera_error_result("找不到该闹钟");
    }
    end_voice_after_single_turn();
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
    {
        std::lock_guard lock(s_voice_search_mu);
        if (s_voice_search_active.load(std::memory_order_acquire) && s_voice_search_is_memo) {
            // Release lock before calling finish_voice_search_internal below.
        } else if (s_last_voice_search_is_memo.load(std::memory_order_acquire) &&
                   (esp_timer_get_time() - s_last_voice_search_finish_us.load(std::memory_order_acquire)) < 4000000LL &&
                   Display::get_instance().current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo)) {
            return mcp_object({{"ok", true}, {"text", text}, {"note", "已通过语音便签保存"}});
        }
    }
    if (s_voice_search_active.load(std::memory_order_acquire)) {
        bool is_memo = false;
        {
            std::lock_guard lock(s_voice_search_mu);
            is_memo = s_voice_search_active.load(std::memory_order_acquire) && s_voice_search_is_memo;
        }
        if (is_memo) {
            finish_voice_search_internal(0, text, "", true);
            return mcp_object({{"ok", true}, {"text", text}, {"note", "已通过语音便签保存"}});
        }
    }
    const uint16_t id = watch_memo::MemoManager::get_instance().add(text);
    if (id == 0) return make_camera_error_result("保存便签失败，请稍后重试");
    show_emote_system_hint("已记便签: " + text);
    end_voice_after_single_turn();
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
    end_voice_after_single_turn();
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
    end_voice_after_single_turn();
    return mcp_object({{"ok", true}, {"id", static_cast<int64_t>(raw_id)}});
}

static service::FunctionResult timer_callback(service::FunctionParameterMap &&params)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
    const auto action = get_string_param(params, "action");
    auto &display = Display::get_instance();
    if (action == "stopwatch_status") {
        const auto sw = display.stopwatch_snapshot();
        return mcp_object({{"ok", true}, {"mode", "stopwatch"}, {"running", sw.running},
                           {"elapsed_ms", static_cast<int64_t>(sw.elapsed_ms)},
                           {"lap_count", static_cast<int64_t>(sw.lap_count)}});
    }
    if (action == "stopwatch_start" || action == "stopwatch_pause" ||
        action == "stopwatch_resume" || action == "stopwatch_lap" || action == "stopwatch_reset") {
        const std::string sub = action.substr(10);
        if (!display.control_stopwatch(sub)) return make_camera_error_result("秒表暂不可用");
        if (sub == "start" || sub == "resume") end_voice_after_page_reply();
        else end_voice_after_single_turn();
        return mcp_object({{"ok", true}, {"mode", "stopwatch"}, {"action", sub}});
    }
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
    else end_voice_after_single_turn();
    return mcp_object({{"ok", true}, {"state", "queued"}});
}

static service::FunctionResult music_like_callback(service::FunctionParameterMap &&)
{
    if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
    std::string title;
    bool already_liked = false;
    std::string err;
    if (!Display::get_instance().like_netease_current(title, already_liked, err)) {
        return make_camera_error_result(err.empty() ? "无法收藏当前歌曲" : err);
    }
    end_voice_after_single_turn();
    return mcp_object({
        {"ok", true},
        {"title", title},
        {"already_liked", already_liked},
        {"reply_hint", already_liked ? ("《" + title + "》已经在你的网易云我喜欢列表里啦")
                                     : ("已将《" + title + "》收藏到网易云我喜欢")},
    });
}

static service::FunctionResult watch_guide_callback(service::FunctionParameterMap &&params)
{
    const std::string topic = to_lower_ascii(get_string_param(params, "topic", "all"));
    const auto cfg = watch_config::get();
    const auto st = watch_game::snapshot();
    boost::json::object resp{{"ok", true}, {"topic", topic}};

    if (topic == "camera_voice_shutter" || topic == "all" || topic.find("拍照") != std::string::npos || topic.find("语音") != std::string::npos) {
        resp["camera_voice_shutter"] = {
            {"enabled", cfg.camera_voice_shutter},
            {"summary", "拍照语音开关：在设置里或让小智开启后，相机页顶部会出现麦克风图标；点亮图标后直接说「拍照」或「录像」，手表会3秒倒计时自动拍照或开始录像，拍摄前会自动熄灭头顶绿灯避免画面泛绿，退出相机后自动恢复关闭省电。"},
        };
    }
    if (topic == "status_led" || topic == "all" || topic.find("灯") != std::string::npos || topic.find("led") != std::string::npos) {
        resp["status_led"] = {
            {"enabled", cfg.status_led_enabled},
            {"summary", "头顶绿色状态指示灯：位于两只猫耳中间，小智聆听/说话或拍照语音待命时亮起提示状态，录像与快门瞬间自动熄灭防止影响画面。"},
        };
    }
    if (topic == "gamebox" || topic == "game_stats" || topic == "wheel" || topic == "all" ||
        topic.find("游戏") != std::string::npos || topic.find("转盘") != std::string::npos) {
        const auto &g2048 = st.games[static_cast<size_t>(watch_game::GameId::G2048)];
        const auto &gpin = st.games[static_cast<size_t>(watch_game::GameId::Pin)];
        const auto &gsnake = st.games[static_cast<size_t>(watch_game::GameId::Snake)];
        const auto &grfx = st.games[static_cast<size_t>(watch_game::GameId::Reflex)];
        const auto &gsch = st.games[static_cast<size_t>(watch_game::GameId::Schulte)];
        resp["gamebox"] = {
            {"summary", "游戏盒内置6款圆屏小游戏：2048、见缝插针（1-12关，自动记上次关卡且可点顶部选关）、贪吃蛇、极速反应、舒尔特专注方格、幸运转盘（左右滑切换自定义转盘/抉择/3D骰子/3D抛硬币，支持小智语音和云端自定义选项），以及本地和云端同步的游戏记录。"},
            {"total_plays", static_cast<int64_t>(watch_game::total_plays())},
            {"g2048_plays", static_cast<int64_t>(g2048.plays)},
            {"g2048_best_score", static_cast<int64_t>(g2048.best)},
            {"g2048_best_tile", static_cast<int64_t>(g2048.aux)},
            {"pin_plays", static_cast<int64_t>(gpin.plays)},
            {"pin_max_level", static_cast<int64_t>(gpin.best)},
            {"pin_last_level", static_cast<int64_t>(watch_game::pin_last_level())},
            {"pin_clears", static_cast<int64_t>(gpin.aux)},
            {"snake_plays", static_cast<int64_t>(gsnake.plays)},
            {"snake_best_score", static_cast<int64_t>(gsnake.best)},
            {"snake_best_len", static_cast<int64_t>(gsnake.aux)},
            {"reflex_plays", static_cast<int64_t>(grfx.plays)},
            {"reflex_best_ms", static_cast<int64_t>(grfx.best)},
            {"schulte_plays", static_cast<int64_t>(gsch.plays)},
            {"schulte_best_3x3_cs", static_cast<int64_t>(gsch.best)},
            {"schulte_best_4x4_cs", static_cast<int64_t>(gsch.aux)},
            {"wheel_plays", static_cast<int64_t>(st.wheel_plays)},
            {"wheel_title", cfg.wheel_title},
            {"wheel_options", cfg.wheel_options},
        };
        const auto gb = watch_game::global_best();
        if (gb.valid) {
            resp["global_game_best"] = {
                {"players", static_cast<int64_t>(gb.players)},
                {"g2048_best", static_cast<int64_t>(gb.g2048.value)},
                {"pin_best", static_cast<int64_t>(gb.pin.value)},
                {"snake_best", static_cast<int64_t>(gb.snake.value)},
                {"reflex_best_ms", static_cast<int64_t>(gb.reflex.value)},
                {"schulte3_best_cs", static_cast<int64_t>(gb.schulte3.value)},
                {"schulte4_best_cs", static_cast<int64_t>(gb.schulte4.value)},
            };
        }
    }
    if (topic == "doodle" || topic == "mailbox" || topic == "all" ||
        topic.find("涂鸦") != std::string::npos || topic.find("信箱") != std::string::npos) {
        resp["doodle_mailbox"] = {
            {"summary", "涂鸦信箱：可在手表和云端网页之间远程双向互发手绘涂鸦信，收到来信后弹出信封动效，点打开全屏黑底逐笔回放绘制过程，也支持直接回画一封发往云端。"},
            {"unread_count", static_cast<int64_t>(watch_doodle::unread_count())},
            {"total_count", static_cast<int64_t>(watch_doodle::list().size())},
        };
    }
    if (topic == "netease" || topic == "pomodoro" || topic == "ota" || topic == "all") {
        resp["other_features"] = {
            {"netease", "网易云音乐（需绑定云端并扫码登录）：支持播放我喜欢、在线搜歌、滚动歌词、听歌自动缓存到SD卡与离线播放。"},
            {"pomodoro", "计时器内置倒计时与番茄专注钟，另有独立秒表和闹钟。"},
            {"ota", "系统更新支持无线后台下载与校验后重启安装。"},
        };
    }
    return mcp_object(std::move(resp));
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
            .description = "仅打开应用页面。听歌用Music.Play，搜歌用Music.Search，改默认播放器用Music.Preferences，拍照用Camera.TakePhoto，看画面用Camera.Inspect。",
            .parameters = {
                {
                    .name = "app_id",
                    .description = "music,netease,mailbox,doodle_compose,woodfish,memo,stopwatch,timer,alarm,album,game,2048,pin,snake,reflex,schulte,wheel,dice,coin,game_records,settings,emote,launcher,control_center,notifications,minus_one,weather,files,wifi,about",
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
            .description = "设备搜歌(禁用平台自带搜歌)。用户说搜歌/搜索XX/找歌时提取歌名或歌手填入query调用，打开搜索结果不自动播。",
            .parameters = {
                {.name = "app", .description = "netease/music，未指定留空", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {
                    .name = "query",
                    .description = "歌名或歌手关键词",
                    .type = service::FunctionValueType::String,
                },
                {
                    .name = "source",
                    .description = "online(默认)/local/auto",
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
            .description = "查SD卡本地曲库列表。问本地有没有某歌先调本工具。",
            .parameters = {{
                .name = "offset", .description = "分页偏移",
                .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(0.0),
            }},
            .require_scheduler = false,
        },
        .callback = music_list_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.Play",
            .description = "听歌/放歌/点歌/继续播/播我喜欢(library=liked)。本地有则直播，无则自动用默认播放器开搜索页。只确认一次勿调Conversation.End。未指定播放器app留空。",
            .parameters = {
                {.name = "app", .description = "netease/music，未指定留空", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {.name = "library", .description = "我喜欢传liked", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {
                    .name = "track_id",
                    .description = "已有曲目ID",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string("")),
                },
                {
                    .name = "query",
                    .description = "歌名(留空继续播)",
                    .type = service::FunctionValueType::String,
                    .default_value = service::FunctionValue(std::string("")),
                },
                {
                    .name = "source",
                    .description = "auto/local/online",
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
            .description = "控播放暂停/继续/停止/切歌/进度。自动结束时只确认一次勿调Conversation.End。",
            .parameters = {
                {
                    .name = "action",
                    .description = "pause/resume/stop/next/previous/seek",
                    .type = service::FunctionValueType::String,
                },
                {.name = "position_seconds", .description = "seek秒数",
                 .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(-1.0)},
            },
            .require_scheduler = false,
        },
        .callback = music_control_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.Status",
            .description = "查当前播放歌曲/状态/进度/下载。",
            .require_scheduler = false,
        },
        .callback = music_status_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Music.Download",
            .description = "用户明确下载时保存歌曲到SD卡。",
            .parameters = {
                {.name = "app", .description = "netease/music", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {.name = "query", .description = "歌名", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {
                    .name = "track_id",
                    .description = "曲目ID(留空当前歌)",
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
            .description = "查音乐下载进度。",
            .parameters = {
                {
                    .name = "request_id",
                    .description = "任务ID(0为当前)",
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
            .description = "设/改闹钟。有具体提醒时间必填label；无时间记事用Memo.Add。",
            .parameters = {
                {.name = "id", .description = "修改ID(新建省略)", .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(0.0)},
                {.name = "hour", .description = "24h(0-23)", .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(-1.0)},
                {.name = "minute", .description = "分(0-59)", .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(-1.0)},
                {.name = "repeat", .description = "once/daily/weekday/weekend", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
                {.name = "label", .description = "提醒内容", .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
            },
            .require_scheduler = false,
        },
        .callback = alarm_set_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Alarm.List",
            .description = "查所有闹钟列表。",
            .require_scheduler = false,
        },
        .callback = alarm_list_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Alarm.Delete",
            .description = "按ID删闹钟。",
            .parameters = {
                {.name = "id", .description = "闹钟ID", .type = service::FunctionValueType::Number},
            },
            .require_scheduler = false,
        },
        .callback = alarm_delete_callback,
    });
    tools.push_back(mcp_utils::CustomTool{
        .schema = {
            .name = "Weather.Query",
            .description = "查手表当前城市实时天气。",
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
    add("Device.Status", "查电量/存储/Wi-Fi/亮度/音量/固件/OTA/各项开关/转盘/游戏/绑定状态。", {},
        device_status_callback);
    add("Device.Control", "调音量(大声volume_up+30%/小声volume_down-30%,须报百分比或最值勿反问)/亮度/静音/蓝牙/更新/开关。",
        {
            {.name = "action", .description = "volume,volume_delta,volume_up,volume_down,brightness,brightness_delta,mute,bluetooth,bluetooth_status,check_update,camera_voice_shutter,status_led,power_saver,woodfish_mute,ui_theme",
             .type = service::FunctionValueType::String},
            {.name = "value", .description = "数值/开关(1开0关)/主题(0/1/2)",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(-101.0)},
        }, device_control_callback);
    add("Conversation.End", "仅在无自动结束工具且单步完成/告别时在最后回复前调一次；有自动结束声明时勿调。", {}, [](service::FunctionParameterMap &&) {
        {
            std::lock_guard lock(s_voice_music_mutex);
            if (s_voice_music || s_voice_page_exit) {
                ESP_LOGI("VoCatVoice", "End already handled by pending action");
                return mcp_object({{"ok", true}, {"state", "ending_after_reply"},
                                   {"instruction", "正在结束，不再回复或重复确认。"}});
            }
        }
        const bool accepted = request_voice_end(VoiceEnd::Model);
        ESP_LOGI("VoCatVoice", "MCP End accepted=%d", accepted);
        return mcp_object({{"ok", accepted}, {"state", accepted ? "ending_after_reply" : "not_available"}});
    });
    add("Alarm.Control", "启停/关闭/贪睡闹钟。",
        {
            {.name = "action", .description = "enable/disable/dismiss/snooze", .type = service::FunctionValueType::String},
            {.name = "id", .description = "闹钟ID", .type = service::FunctionValueType::Number,
             .default_value = service::FunctionValue(0.0)},
        }, alarm_control_callback);
    add("Weather.City", "查/切/增/删天气城市。",
        {
            {.name = "city", .description = "城市名(留空查列表)",
             .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
            {.name = "action", .description = "select/add/remove",
             .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string("select"))},
            {.name = "longitude", .description = "经度",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(181.0)},
            {.name = "latitude", .description = "纬度",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(91.0)},
        },
        weather_city_callback);
    add("Timer.Control", "控倒计时/番茄钟/秒表。",
        {
            {.name = "action", .description = "start,pomodoro,pomodoro_break,pause,resume,reset,status,stopwatch_start,stopwatch_pause,stopwatch_resume,stopwatch_lap,stopwatch_reset,stopwatch_status",
             .type = service::FunctionValueType::String},
            {.name = "seconds", .description = "秒数",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(0.0)},
        }, timer_callback);
    add("Memo.Add", "添无时间便签(有提醒时间改用Alarm.Set)。",
        {
            {.name = "text", .description = "便签内容", .type = service::FunctionValueType::String},
        }, memo_add_callback);
    add("Memo.List", "查所有便签。", {}, memo_list_callback);
    add("Music.Preferences", "查询或修改默认音乐播放器。改默认播放器必调本工具传app，保存后只简短确认一次勿重复勿调Conversation.End。",
        {{.name = "app", .description = "music原音乐/netease网易云/unset清除/留空查询",
          .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())}},
        music_preferences_callback);
    add("Woodfish.Strike", "敲电子木鱼计数。", {}, [](service::FunctionParameterMap &&) {
        if (!queue_terminal_voice_action([] { Display::get_instance().strike_woodfish(); })) {
            return make_camera_error_result("木鱼操作繁忙");
        }
        return music_json({{"ok", true}, {"status", "queued"}});
    });
    add("Memo.Done", "标记便签完成状态。",
        {
            {.name = "id", .description = "便签ID", .type = service::FunctionValueType::Number},
            {.name = "done", .description = "1完成0未完", .type = service::FunctionValueType::Number,
             .default_value = service::FunctionValue(1.0)},
        }, memo_done_callback);
    add("Memo.Delete", "删便签。",
        {
            {.name = "id", .description = "便签ID", .type = service::FunctionValueType::Number},
        }, memo_delete_callback);
    add("Music.Like", "收藏当前网易云歌曲到我喜欢(仅收藏)。", {}, music_like_callback);
    add("Watch.Guide", "查功能说明(拍照语音/绿灯/游戏/涂鸦信箱/网易云/OTA)、游戏战绩与未读信数。",
        {
            {.name = "topic", .description = "camera_voice_shutter/status_led/gamebox/game_stats/doodle/mailbox/wheel/netease/pomodoro/ota/all",
             .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string("all"))},
        }, watch_guide_callback);
    add("Wheel.Configure", "建/改/追加幸运转盘并打开(2-8项,|或逗号分隔)。",
        {
            {.name = "title", .description = "标题",
             .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string())},
            {.name = "options", .description = "选项(|或逗号分隔)",
             .type = service::FunctionValueType::String},
            {.name = "mode", .description = "replace/append",
             .type = service::FunctionValueType::String, .default_value = service::FunctionValue(std::string("replace"))},
            {.name = "auto_spin", .description = "1立即转0不转",
             .type = service::FunctionValueType::Number, .default_value = service::FunctionValue(0.0)},
        },
        [](service::FunctionParameterMap &&params) -> service::FunctionResult {
            if (cam_voice_suppresses_mcp()) return make_cam_voice_ignored_result();
            const std::string raw_title = get_string_param(params, "title");
            const std::string raw_opts = get_string_param(params, "options");
            const std::string mode = to_lower_ascii(get_string_param(params, "mode", "replace"));
            if (raw_opts.empty()) return make_camera_error_result("请提供转盘选项");
            bool auto_spin = false;
            if (auto it = params.find("auto_spin"); it != params.end()) {
                if (const auto *b = std::get_if<bool>(&it->second)) auto_spin = *b;
                else if (const auto *d = std::get_if<double>(&it->second)) auto_spin = (*d >= 0.5);
            }
            const auto cur = watch_config::get();
            std::string merged_opts = raw_opts;
            if (mode == "append" && !cur.wheel_options.empty()) {
                merged_opts = cur.wheel_options + "|" + raw_opts;
            }
            const std::string title = watch_config::sanitize_wheel_title(
                raw_title.empty() ? (mode == "append" ? cur.wheel_title : std::string("幸运转盘")) : raw_title);
            const std::string opts = watch_config::sanitize_wheel_options(merged_opts);
            if (!Display::get_instance().open_wheel_with_options(title, opts, auto_spin)) {
                return make_camera_error_result("转盘页面未就绪");
            }
            end_voice_after_page_reply();
            return mcp_object({{"ok", true}, {"title", title}, {"options", opts}, {"mode", mode}, {"auto_spin", auto_spin}});
        });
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
