#include "netease_trace.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <unistd.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "modules/storage/storage_manager.hpp"

#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
#include "esp_private/panic_internal.h"
#include "freertos/task.h"
#include "freertos/freertos_debug.h"
#include "riscv/rvruntime-frames.h"
#include "soc/cache_reg.h"
#include "soc/hp_system_reg.h"
#include "soc/soc.h"

extern "C" char _iram_text_start[], _iram_text_end[], _text_start[], _text_end[];
extern "C" void __real_esp_panic_handler(panic_info_t *info);
extern "C" TaskHandle_t volatile pxCurrentTCBs[configNUMBER_OF_CORES];
#endif

namespace {

constexpr uint32_t kMagic = 0x4e455431;
constexpr uint32_t kEntries = 48;
constexpr uint32_t kPanicMagic = 0x50414e35;
constexpr size_t kTaskNameBytes = 24;
constexpr size_t kStackCandidates = 12;
constexpr char kPath[] = "/sdcard/netease-crash.log";
constexpr char kTemp[] = "/sdcard/.netease-crash.part";
constexpr const char *kHistory[] = {kPath, "/sdcard/netease-crash.1.log",
                                   "/sdcard/netease-crash.2.log", "/sdcard/netease-crash.3.log"};

struct Entry {
    uint32_t ms;
    netease_trace::Step step;
    int arg;
    int detail;
};

struct Trace {
    uint32_t magic;
    uint32_t count;
    uint8_t build[8];
    Entry entries[kEntries];
};

struct PanicSnapshot {
    uint32_t magic;
    int core, exception;
    uint32_t pc, ra, sp, cause, value;
    uint32_t task_handle, task_saved_sp, task_stack_end;
    char task[kTaskNameBytes];
    size_t candidate_count;
    uint32_t candidates[kStackCandidates];
    uint32_t core_timeout, l1_fail, l1_data_addr, l2_fail, l2_addr;
    uint32_t l1_instruction_addr[2];
};

RTC_NOINIT_ATTR Trace live;
RTC_NOINIT_ATTR PanicSnapshot live_panic;
Trace previous;
PanicSnapshot previous_panic;
esp_reset_reason_t reset_reason;
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
DRAM_ATTR uintptr_t task_name_offset = 0;
#endif

}

#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
extern "C" void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    // The SDK supplies the exception frame. Persist only registers and executable stack words.
    volatile auto &capture = live_panic;
    if (capture.magic == kPanicMagic) {
        __real_esp_panic_handler(info);
        return;
    }
    capture.core = info->core;
    capture.exception = info->exception;
    capture.pc = reinterpret_cast<uintptr_t>(info->addr);
    capture.ra = 0;
    capture.sp = 0;
    capture.cause = 0;
    capture.value = 0;
    capture.task_handle = 0;
    capture.task_saved_sp = 0;
    capture.task_stack_end = 0;
    capture.task[0] = '\0';
    capture.candidate_count = 0;
    capture.core_timeout = 0;
    capture.l1_fail = 0;
    capture.l1_data_addr = 0;
    capture.l2_fail = 0;
    capture.l2_addr = 0;
    capture.l1_instruction_addr[0] = 0;
    capture.l1_instruction_addr[1] = 0;
    // The scheduler keeps the task control block in SRAM even when its stack uses PSRAM.
    const auto offset = task_name_offset;
    if (offset && info->core >= 0 && info->core < configNUMBER_OF_CORES) {
        const TaskHandle_t current = pxCurrentTCBs[info->core];
        const auto handle = reinterpret_cast<uintptr_t>(current);
        if ((handle & 3) == 0 && handle >= SOC_DRAM_LOW && handle <= SOC_DRAM_HIGH - sizeof(StaticTask_t)) {
            capture.task_handle = handle;
            TaskSnapshot_t task_state;
            if (vTaskGetSnapshot(current, &task_state) == pdTRUE) {
                capture.task_saved_sp = reinterpret_cast<uintptr_t>(task_state.pxTopOfStack);
                capture.task_stack_end = reinterpret_cast<uintptr_t>(task_state.pxEndOfStack);
            }
            const auto *name = reinterpret_cast<const volatile char *>(handle + offset);
            size_t i = 0;
            for (; i < configMAX_TASK_NAME_LEN && i + 1 < kTaskNameBytes; ++i) {
                const char c = name[i];
                if (c == '\0') break;
                capture.task[i] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                   (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') ? c : '_';
            }
            capture.task[i] = '\0';
        }
    }
    const auto *frame = static_cast<const RvExcFrame *>(info->frame);
    if (frame) {
        capture.pc = frame->mepc;
        capture.ra = frame->ra;
        const auto sp = static_cast<uintptr_t>(frame->sp);
        capture.sp = sp;
        capture.cause = frame->mcause;
        capture.value = frame->mtval;
        // Capture read-only status before the reset clears it. Do not read from PSRAM here.
        if (frame->mcause == 5 || frame->mcause == 7 || frame->mcause == ETS_CACHEERR_INUM) {
            capture.core_timeout = REG_READ(HP_SYSTEM_CORE_TIMEOUT_INT_RAW_REG);
            capture.l1_fail = REG_READ(CACHE_L1_CACHE_ACS_FAIL_INT_RAW_REG);
            capture.l1_data_addr = REG_READ(CACHE_L1_DCACHE_ACS_FAIL_ADDR_REG);
            capture.l1_instruction_addr[0] = REG_READ(CACHE_L1_ICACHE0_ACS_FAIL_ADDR_REG);
            capture.l1_instruction_addr[1] = REG_READ(CACHE_L1_ICACHE1_ACS_FAIL_ADDR_REG);
            capture.l2_fail = REG_READ(CACHE_L2_CACHE_ACS_FAIL_INT_RAW_REG);
            capture.l2_addr = REG_READ(CACHE_L2_CACHE_ACS_FAIL_ADDR_REG);
        }
        constexpr size_t kStackScanBytes = 256;
        if (sp >= SOC_DRAM_LOW && sp <= SOC_DRAM_HIGH - kStackScanBytes && (sp & 3) == 0) {
            const auto *stack = reinterpret_cast<const volatile uint32_t *>(sp);
            size_t count = 0;
            for (size_t i = 0; i < kStackScanBytes / sizeof(uint32_t) && count < kStackCandidates; ++i) {
                const auto pc = stack[i];
                if ((pc & 1) == 0 &&
                        ((pc >= reinterpret_cast<uintptr_t>(_text_start) && pc < reinterpret_cast<uintptr_t>(_text_end)) ||
                         (pc >= reinterpret_cast<uintptr_t>(_iram_text_start) && pc < reinterpret_cast<uintptr_t>(_iram_text_end)))) {
                    capture.candidates[count++] = pc;
                }
            }
            capture.candidate_count = count;
        }
    }
    asm volatile("fence rw,w" ::: "memory");
    capture.magic = kPanicMagic;
    __real_esp_panic_handler(info);
}
#endif

void netease_trace::init()
{
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    const auto task = xTaskGetCurrentTaskHandle();
    if (task) {
        const auto offset = reinterpret_cast<uintptr_t>(pcTaskGetName(task)) - reinterpret_cast<uintptr_t>(task);
        if (offset <= sizeof(StaticTask_t) - configMAX_TASK_NAME_LEN) task_name_offset = offset;
    }
#endif
    reset_reason = esp_reset_reason();
    switch (reset_reason) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_CPU_LOCKUP:
        if (live.magic == kMagic) previous = live;
        if (live_panic.magic == kPanicMagic) {
            previous_panic = live_panic;
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
            // Early boot failures may recur before the SD card is mounted.
            const auto &p = previous_panic;
            if (p.cause == 5 || p.cause == 7) {
                ESP_LOGE("VoCatBoot", "previous memory fault core=%d cause=%lu pc=%08lx addr=%08lx timeout=%08lx l1=%08lx d=%08lx l2=%08lx",
                         p.core, (unsigned long)p.cause, (unsigned long)p.pc, (unsigned long)p.value,
                         (unsigned long)p.core_timeout, (unsigned long)p.l1_fail,
                         (unsigned long)p.l1_data_addr, (unsigned long)p.l2_fail);
            } else if (p.cause == ETS_CACHEERR_INUM) {
                ESP_LOGE("VoCatBoot", "previous cache fault core=%d pc=%08lx raw=%08lx i0=%08lx i1=%08lx d=%08lx",
                         p.core, (unsigned long)p.pc, (unsigned long)p.l1_fail,
                         (unsigned long)p.l1_instruction_addr[0], (unsigned long)p.l1_instruction_addr[1],
                         (unsigned long)p.l1_data_addr);
            }
#endif
        }
        break;
    default: break;
    }
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    // RAW can survive a software reset or a USB flash. The previous crash
    // record has already been copied above. Only acknowledge latched bits
    // without an interrupt owner. Never change protection or thresholds.
    constexpr uint32_t timeout_bits = HP_SYSTEM_CORE0_IBUS_TIMEOUT_INT_CLR |
                                      HP_SYSTEM_CORE1_IBUS_TIMEOUT_INT_CLR |
                                      HP_SYSTEM_CORE0_DBUS_TIMEOUT_INT_CLR |
                                      HP_SYSTEM_CORE1_DBUS_TIMEOUT_INT_CLR;
    const uint32_t latched = REG_READ(HP_SYSTEM_CORE_TIMEOUT_INT_RAW_REG) & timeout_bits;
    if (latched) {
        const uint32_t pending = latched & ~REG_READ(HP_SYSTEM_CORE_TIMEOUT_INT_ENA_REG);
        if (pending) REG_WRITE(HP_SYSTEM_CORE_TIMEOUT_INT_CLR_REG, pending);
        ESP_LOGW("VoCatBoot", "boot bus status=%08lx baseline=%08lx",
                 static_cast<unsigned long>(latched),
                 static_cast<unsigned long>(REG_READ(HP_SYSTEM_CORE_TIMEOUT_INT_RAW_REG)));
    }
#endif
    live = {};
    live_panic.magic = 0;
    std::copy_n(esp_app_get_description()->app_elf_sha256, sizeof(live.build), live.build);
    live.magic = kMagic;
}

void netease_trace::mark(Step step, int arg, int detail)
{
    const auto ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&lock);
    if (live.magic == kMagic) {
        live.entries[live.count % kEntries] = {ms, step, arg, detail};
        ++live.count;
    }
    portEXIT_CRITICAL(&lock);
}

void netease_trace::save_previous()
{
    if (previous.magic != kMagic && previous_panic.magic != kPanicMagic) return;
    storage::SdAccess sd;
    if (!sd) return;
    auto *file = std::fopen(kTemp, "wb");
    if (!file) return;
    std::fprintf(file, "reset_reason=%d previous_build=", static_cast<int>(reset_reason));
    for (auto byte : previous.build) std::fprintf(file, "%02x", static_cast<unsigned>(byte));
    std::fprintf(file, "\n1=view 2=click 3=back 4=scroll_end 5=rebuild_begin 6=rebuild_end 7=more 8=spi_error"
                       " 9=stream_quality 10=stream_state 11=stream_buffer 12=stream_interrupted"
                       " 13=monitor 14=monitor_nvs 15=launcher 16=monitor_ui\n"
                       "launcher: 0=exit 1=enter 2=icon_open(detail=slot, zero-based) 3=icon_animation_done\n"
                       "monitor_ui: 1=permission_tap 2=reveal_done\n");
    std::fprintf(file, "uptime_ms,step,arg,detail\n");
    const uint32_t start = previous.count - std::min(previous.count, kEntries);
    for (uint32_t i = start; i < previous.count; ++i) {
        const auto &e = previous.entries[i % kEntries];
        std::fprintf(file, "%lu,%lu,%d,%d\n", static_cast<unsigned long>(e.ms),
                     static_cast<unsigned long>(e.step), e.arg, e.detail);
    }
    if (previous_panic.magic == kPanicMagic) {
        const auto &p = previous_panic;
        std::fprintf(file, "panic core=%d exception=%d pc=%08lx ra=%08lx sp=%08lx cause=%08lx value=%08lx",
                     p.core, p.exception, static_cast<unsigned long>(p.pc), static_cast<unsigned long>(p.ra),
                     static_cast<unsigned long>(p.sp), static_cast<unsigned long>(p.cause), static_cast<unsigned long>(p.value));
        if (p.task[0]) {
            std::fprintf(file, " task=%s tcb=%08lx saved_sp=%08lx stack_end=%08lx",
                p.task, static_cast<unsigned long>(p.task_handle), static_cast<unsigned long>(p.task_saved_sp),
                static_cast<unsigned long>(p.task_stack_end));
        }
        std::fputc('\n', file);
        if (p.cause == 5 || p.cause == 7 || p.l1_fail || p.l2_fail) {
            std::fprintf(file, "memory_fault core_timeout=%08lx l1_raw=%08lx l1_dcache_addr=%08lx l2_raw=%08lx l2_addr=%08lx\n",
                         static_cast<unsigned long>(p.core_timeout), static_cast<unsigned long>(p.l1_fail),
                         static_cast<unsigned long>(p.l1_data_addr), static_cast<unsigned long>(p.l2_fail),
                         static_cast<unsigned long>(p.l2_addr));
            std::fprintf(file, "l1_icache0_addr=%08lx l1_icache1_addr=%08lx\n",
                         static_cast<unsigned long>(p.l1_instruction_addr[0]),
                         static_cast<unsigned long>(p.l1_instruction_addr[1]));
        }
        if (p.candidate_count) {
            std::fprintf(file, "stack_pc=");
            for (size_t i = 0; i < std::min(p.candidate_count, kStackCandidates); ++i) {
                std::fprintf(file, "%s%08lx", i ? "," : "", static_cast<unsigned long>(p.candidates[i]));
            }
            std::fprintf(file, "\n");
        }
    }
    const bool flushed = !std::ferror(file) && std::fflush(file) == 0 && fsync(fileno(file)) == 0;
    const bool closed = std::fclose(file) == 0;
    if (flushed && closed) {
        bool rotated = std::remove(kHistory[3]) == 0 || errno == ENOENT;
        for (size_t i = 3; rotated && i > 0; --i) {
            rotated = std::rename(kHistory[i - 1], kHistory[i]) == 0 || errno == ENOENT;
        }
        if (rotated && std::rename(kTemp, kPath) == 0) {
            previous = {};
            previous_panic = {};
            return;
        }
    }
    std::remove(kTemp);
}

extern "C" void vocat_lcd_record_error(int operation, int result)
{
    netease_trace::mark(netease_trace::Step::SpiError, operation, result);
}
