#pragma once

#include <cstdint>

namespace netease_trace {

enum class Step : uint32_t {
    View = 1,
    Click,
    Back,
    ScrollEnd,
    RebuildBegin,
    RebuildEnd,
    More,
    SpiError,
    StreamQuality,
    StreamState,
    StreamBuffer,
    StreamInterrupted,
    Monitor,
    MonitorNvs,
    Launcher,
    MonitorUi,
};

void init();
void mark(Step step, int arg = 0, int detail = 0);
void save_previous();

}
