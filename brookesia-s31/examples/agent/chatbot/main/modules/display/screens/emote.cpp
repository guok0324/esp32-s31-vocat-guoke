/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/display/display.hpp"
#include "emote.hpp"

using namespace esp_brookesia;
using AgentHelper = service::helper::AgentManager;
using WifiHelper = service::helper::Wifi;
using EmoteHelper = service::helper::ExpressionEmote;

bool ai_agents_should_resume();
void ai_agents_refresh_bt_emote_banner();
void ai_agents_set_conversation_enabled(bool enabled);

ScreenEmote::ScreenEmote():
    StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote))
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
}

ScreenEmote::~ScreenEmote()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
}

bool ScreenEmote::on_enter(const std::string &from_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGI("Entering '%1%' from '%2%' with action '%3%'", get_name(), from_state, action);
    ai_agents_set_conversation_enabled(true);

    // Trigger initial agent start on boot (from_state is empty), or resume a deferred
    // auto-restart that fired while the user was away on another UI screen.
    const bool cold_boot = from_state.empty();
    const bool need_start = cold_boot || ai_agents_should_resume();
    if (need_start && AgentHelper::is_running() && WifiHelper::is_running()) {
        auto wifi_state_handler = [this, cold_boot](service::FunctionResult && result) {
            BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

            BROOKESIA_CHECK_FALSE_EXIT(result.success, "Failed to get WiFi state: %1%", result.error_message);

            auto &data = result.get_data<std::string>();
            WifiHelper::GeneralState wifi_state = WifiHelper::GeneralState::Max;
            auto parse_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(data, wifi_state);
            BROOKESIA_CHECK_FALSE_EXIT(parse_result, "Failed to parse WiFi state");

            if (wifi_state != WifiHelper::GeneralState::Connected) {
                BROOKESIA_LOGD("WiFi is not connected yet (%1%), skip the early agent start", data);
                return;
            }

            if (!cold_boot && !ai_agents_should_resume()) return;
            auto start_agent_result = AgentHelper::call_function_async(
                                          AgentHelper::FunctionId::TriggerGeneralAction,
                                          BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Start)
                                      );
            BROOKESIA_CHECK_FALSE_EXIT(start_agent_result, "Failed to start agent");
        };
        auto wifi_state_result = WifiHelper::call_function_async(WifiHelper::FunctionId::GetGeneralState, wifi_state_handler);
        BROOKESIA_CHECK_FALSE_RETURN(wifi_state_result, true, "Failed to get WiFi state");
    }

    // Activate the emote display source. On cold boot (from_state empty), explicitly show
    // neutral eyes so offline boot is never a black screen. When returning from another screen
    // (ControlCenter / Launcher / Music), do NOT reset the emoji so Emote seamlessly resumes
    // from the exact frame where it paused!
    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Emote), false,
        "Failed to activate emote display source"
    );
    if (EmoteHelper::is_available() && from_state.empty()) {
        EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEmoji, "neutral");
    }
    ai_agents_refresh_bt_emote_banner();

    return true;
}

bool ScreenEmote::on_exit(const std::string &to_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGI("Exiting '%1%' to '%2%' with action '%3%'", get_name(), to_state, action);

    // The page-level gate (display.cpp transition callback) puts the agent to sleep
    // when leaving Emote; there is nothing to do here and the agent is not suspended.

    return true;
}
