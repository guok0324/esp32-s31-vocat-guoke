#pragma once

#include <functional>
#include <string>

namespace watch_intercom {

using DeclineCallback = std::function<void(const std::string &, const char *)>;

void invite(const std::string &token, bool video, bool monitor, const DeclineCallback &decline);
void cancel(const std::string &token = {});
bool busy();
bool connected();
bool foreground_call();
bool video_call();
bool video_camera_enabled();
bool overlay_visible();
bool monitor_page_visible();
void show_monitor_page(bool confirm_stop = false);
void monitor_started();
bool monitor_mic_on();
bool monitor_talking();

} // namespace watch_intercom
