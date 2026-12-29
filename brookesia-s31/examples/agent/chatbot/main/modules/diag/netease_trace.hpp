#pragma once

#include <cstddef>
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

struct BootCrashSummary {
    bool valid = false;
    bool has_panic = false;
    int reset_reason = 0;
    char prev_build[17] = {};
    int core = 0;
    int exception = 0;
    uint32_t pc = 0;
    uint32_t ra = 0;
    uint32_t sp = 0;
    uint32_t cause = 0;
    uint32_t value = 0;
    char task[24] = {};
    uint32_t core_timeout = 0;
    uint32_t l1_fail = 0;
    uint32_t l1_data_addr = 0;
    uint32_t l2_fail = 0;
    uint32_t l2_addr = 0;
    size_t stack_pc_count = 0;
    uint32_t stack_pc[8] = {};
    char recent_steps[192] = {};
};

void init();
void mark(Step step, int arg = 0, int detail = 0);
void save_previous();
void log_saved_crashes();
const BootCrashSummary &boot_crash_summary();

}
