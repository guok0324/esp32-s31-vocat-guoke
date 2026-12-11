#pragma once

#include <cstdint>
#include <vector>

namespace watch_cloud::monitor_history {

enum class State : uint8_t { Active, Finished, Paused, Offline, Unavailable, PermissionClosed, Interrupted };

struct Record {
    uint32_t id;
    uint32_t duration_s;
    int64_t started_at;
    int64_t ended_at;
    State state;
};

void init();
void begin();
void finish(State reason);
std::vector<Record> list();
void dismiss(uint32_t id);

} // namespace watch_cloud::monitor_history
