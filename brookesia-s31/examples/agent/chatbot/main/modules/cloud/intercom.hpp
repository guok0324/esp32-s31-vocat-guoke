#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace watch_intercom {

using DeclineCallback = std::function<void(const std::string &, const char *)>;
using AnswerCallback = std::function<void(const std::string &)>;

void invite(const std::string &token, bool video, uint32_t monitor_epoch, const DeclineCallback &decline,
            const AnswerCallback &answer);
void cancel(const std::string &token = {});
void cancel_monitor();
bool busy();
bool connected();
bool foreground_call();
bool video_call();
bool video_camera_enabled();
bool overlay_visible();
bool monitor_page_visible();
void show_monitor_page(bool confirm_stop = false);
bool monitor_started(uint32_t epoch);
bool monitor_notice_shown(uint32_t epoch);
bool monitor_mic_on();
bool monitor_talking();

} // namespace watch_intercom
