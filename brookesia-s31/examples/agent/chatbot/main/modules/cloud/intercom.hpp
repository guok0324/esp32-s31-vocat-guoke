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
bool overlay_visible();

} // namespace watch_intercom
