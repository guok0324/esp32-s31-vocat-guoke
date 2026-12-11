/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef ESP_PLATFORM

#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <pthread.h>

#include "sdkconfig.h"

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace {

// Compact internal-SRAM pthread mutex implementation for ESP32-S31.
//
// Why this exists:
// 1. Standard ESP-IDF pthread_mutex allocates a ~104 B FreeRTOS Queue_t per mutex.
//    With ~300 active C++ std::mutex / boost::mutex instances, that consumes ~31 KB of
//    precious internal SRAM.
// 2. Placing FreeRTOS Queue_t (with portMUX_TYPE xQueueLock) in PSRAM triggers ESP32-S31
//    critical-section Load access faults when Core 1 performs cache maintenance.
// 3. Using a 16-byte internal-SRAM CompactMutex slab (384 slots = 6 KB, zero heap overhead)
//    paired with a 12-slot static internal-SRAM WaitSlot binary semaphore pool (~1.1 KB)
//    keeps 100% of lock/unlock/critical-section state in internal SRAM while reclaiming
//    ~24 KB of internal SRAM and never reading/writing caller PSRAM *mutex inside critical
//    sections.

constexpr size_t kSlabCount = 384;
constexpr size_t kWaitSlotCount = 12;
constexpr uint8_t kFlagInUse = 0x01;
constexpr uint8_t kFlagFromSlab = 0x02;
constexpr uint32_t kInternalAllocCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

struct WaitSlot {
    StaticSemaphore_t sem_buf;
    SemaphoreHandle_t sem;
    WaitSlot *next;
    TaskHandle_t waiter;
    bool handed_off;
};

struct alignas(4) CompactMutex {
    TaskHandle_t owner;
    WaitSlot *wait_head;
    WaitSlot *wait_tail;
    uint16_t rec_count;
    uint8_t type;
    uint8_t flags;
};

static_assert(sizeof(CompactMutex) == 16, "CompactMutex must remain 16 bytes");

DRAM_ATTR portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
DRAM_ATTR CompactMutex s_slab[kSlabCount];
DRAM_ATTR CompactMutex *s_slab_free = nullptr;
DRAM_ATTR WaitSlot s_wait_slots[kWaitSlotCount];
DRAM_ATTR WaitSlot *s_wait_free = nullptr;
DRAM_ATTR StaticSemaphore_t s_lazy_init_sem_buf;
DRAM_ATTR SemaphoreHandle_t s_lazy_init_sem = nullptr;
DRAM_ATTR uint32_t s_pool_init_state = 0; // 0 = uninit, 1 = initializing, 2 = ready

inline TaskHandle_t current_owner_token()
{
    TaskHandle_t cur = xTaskGetCurrentTaskHandle();
    return cur != nullptr ? cur : reinterpret_cast<TaskHandle_t>(uintptr_t{1});
}

inline bool is_supported_mutex_type(int type)
{
    return type == PTHREAD_MUTEX_NORMAL || type == PTHREAD_MUTEX_RECURSIVE || type == PTHREAD_MUTEX_ERRORCHECK;
}

inline pthread_mutex_t encode_handle(CompactMutex *cm)
{
    return static_cast<pthread_mutex_t>(reinterpret_cast<uintptr_t>(cm) | uintptr_t{1});
}

inline bool is_compact_handle(pthread_mutex_t raw)
{
    // PTHREAD_MUTEX_INITIALIZER is -1 (low 2 bits == 3); real IDF pointers have low 2 bits == 0.
    // Our 4-byte-aligned CompactMutex pointers tagged with |1 uniquely have low 2 bits == 1.
    return (static_cast<uintptr_t>(raw) & uintptr_t{3}) == uintptr_t{1};
}

inline CompactMutex *decode_handle(pthread_mutex_t raw)
{
    return reinterpret_cast<CompactMutex *>(static_cast<uintptr_t>(raw) & ~uintptr_t{1});
}

void ensure_pools_initialized()
{
    if (__atomic_load_n(&s_pool_init_state, __ATOMIC_ACQUIRE) == 2u) {
        return;
    }

    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&s_pool_init_state, &expected, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        s_lazy_init_sem = xSemaphoreCreateMutexStatic(&s_lazy_init_sem_buf);

        CompactMutex *free_cm = nullptr;
        for (size_t i = kSlabCount; i > 0; --i) {
            CompactMutex *cm = &s_slab[i - 1];
            cm->owner = nullptr;
            cm->wait_head = reinterpret_cast<WaitSlot *>(free_cm); // reuse wait_head as freelist next
            cm->wait_tail = nullptr;
            cm->rec_count = 0;
            cm->type = PTHREAD_MUTEX_NORMAL;
            cm->flags = kFlagFromSlab;
            free_cm = cm;
        }
        s_slab_free = free_cm;

        WaitSlot *free_ws = nullptr;
        for (size_t i = kWaitSlotCount; i > 0; --i) {
            WaitSlot *ws = &s_wait_slots[i - 1];
            ws->sem = xSemaphoreCreateBinaryStatic(&ws->sem_buf);
            ws->next = free_ws;
            ws->waiter = nullptr;
            ws->handed_off = false;
            free_ws = ws;
        }
        s_wait_free = free_ws;

        __atomic_store_n(&s_pool_init_state, 2u, __ATOMIC_RELEASE);
        return;
    }

    while (__atomic_load_n(&s_pool_init_state, __ATOMIC_ACQUIRE) != 2u) {
        if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
            vTaskDelay(1);
        }
    }
}

__attribute__((constructor(101))) void init_compact_mutex_pools_early()
{
    ensure_pools_initialized();
}

CompactMutex *alloc_compact_mutex(int type)
{
    ensure_pools_initialized();

    CompactMutex *cm = nullptr;
    portENTER_CRITICAL(&s_lock);
    if (s_slab_free != nullptr) {
        cm = s_slab_free;
        s_slab_free = reinterpret_cast<CompactMutex *>(cm->wait_head);
        cm->owner = nullptr;
        cm->wait_head = nullptr;
        cm->wait_tail = nullptr;
        cm->rec_count = 0;
        cm->type = static_cast<uint8_t>(type);
        cm->flags = kFlagInUse | kFlagFromSlab;
    }
    portEXIT_CRITICAL(&s_lock);

    if (cm != nullptr) {
        return cm;
    }

    // Overflow fallback: still allocate in internal SRAM so critical sections never touch PSRAM.
    cm = static_cast<CompactMutex *>(heap_caps_malloc(sizeof(CompactMutex), kInternalAllocCaps));
    if (cm == nullptr) {
        return nullptr;
    }
    cm->owner = nullptr;
    cm->wait_head = nullptr;
    cm->wait_tail = nullptr;
    cm->rec_count = 0;
    cm->type = static_cast<uint8_t>(type);
    cm->flags = kFlagInUse;
    return cm;
}

void free_compact_mutex(CompactMutex *cm)
{
    if (cm == nullptr) {
        return;
    }
    if ((cm->flags & kFlagFromSlab) != 0) {
        portENTER_CRITICAL(&s_lock);
        cm->owner = nullptr;
        cm->wait_tail = nullptr;
        cm->rec_count = 0;
        cm->flags = kFlagFromSlab;
        cm->wait_head = reinterpret_cast<WaitSlot *>(s_slab_free);
        s_slab_free = cm;
        portEXIT_CRITICAL(&s_lock);
    } else {
        heap_caps_free(cm);
    }
}

// Resolves *mutex strictly OUTSIDE portENTER_CRITICAL so caller PSRAM *mutex is never accessed
// while interrupts are masked.
// Return values:
//   0  : success (*out is non-null CompactMutex*, or nullptr if PTHREAD_MUTEX_INITIALIZER and !allow_lazy_init)
//  -1  : non-compact legacy IDF handle (caller should delegate to __real_pthread_mutex_*)
//  >0  : POSIX error code (EINVAL / ENOMEM)
int resolve_mutex(pthread_mutex_t *mutex, bool allow_lazy_init, CompactMutex **out)
{
    *out = nullptr;
    if (mutex == nullptr) {
        return EINVAL;
    }

    pthread_mutex_t raw = __atomic_load_n(mutex, __ATOMIC_ACQUIRE);
    if (static_cast<intptr_t>(raw) == PTHREAD_MUTEX_INITIALIZER) {
        if (!allow_lazy_init) {
            return 0;
        }
        ensure_pools_initialized();

        const bool use_sem = (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) && (s_lazy_init_sem != nullptr);
        if (use_sem) {
            xSemaphoreTake(s_lazy_init_sem, portMAX_DELAY);
        }

        raw = __atomic_load_n(mutex, __ATOMIC_ACQUIRE);
        if (static_cast<intptr_t>(raw) == PTHREAD_MUTEX_INITIALIZER) {
            CompactMutex *cm = alloc_compact_mutex(PTHREAD_MUTEX_NORMAL);
            if (cm == nullptr) {
                if (use_sem) {
                    xSemaphoreGive(s_lazy_init_sem);
                }
                return ENOMEM;
            }
            raw = encode_handle(cm);
            __atomic_store_n(mutex, raw, __ATOMIC_RELEASE);
        }

        if (use_sem) {
            xSemaphoreGive(s_lazy_init_sem);
        }
    }

    if (raw == 0) {
        return EINVAL;
    }
    if (is_compact_handle(raw)) {
        *out = decode_handle(raw);
        return 0;
    }
    return -1;
}

void return_wait_slot_locked(WaitSlot *slot)
{
    slot->waiter = nullptr;
    slot->handed_off = false;
    slot->next = s_wait_free;
    s_wait_free = slot;
}

int compact_lock(CompactMutex *cm, TickType_t timeout_ticks)
{
    const TaskHandle_t self = current_owner_token();
    const bool infinite = (timeout_ticks == portMAX_DELAY);
    const TickType_t start_tick = infinite ? 0 : xTaskGetTickCount();

    while (true) {
        WaitSlot *slot = nullptr;

        portENTER_CRITICAL(&s_lock);
        if (cm->owner == nullptr) {
            cm->owner = self;
            cm->rec_count = 1;
            portEXIT_CRITICAL(&s_lock);
            return 0;
        }
        if (cm->owner == self) {
            if (cm->type == PTHREAD_MUTEX_RECURSIVE) {
                if (cm->rec_count == UINT16_MAX) {
                    portEXIT_CRITICAL(&s_lock);
                    return EAGAIN;
                }
                ++cm->rec_count;
                portEXIT_CRITICAL(&s_lock);
                return 0;
            }
            if (cm->type == PTHREAD_MUTEX_ERRORCHECK) {
                portEXIT_CRITICAL(&s_lock);
                return EDEADLK;
            }
        }
        if (timeout_ticks == 0) {
            portEXIT_CRITICAL(&s_lock);
            return EBUSY;
        }

        if (s_wait_free != nullptr) {
            slot = s_wait_free;
            s_wait_free = slot->next;
            slot->next = nullptr;
            slot->waiter = self;
            slot->handed_off = false;
            if (cm->wait_tail != nullptr) {
                cm->wait_tail->next = slot;
            } else {
                cm->wait_head = slot;
            }
            cm->wait_tail = slot;
        }
        portEXIT_CRITICAL(&s_lock);

        if (slot == nullptr) {
            // All 12 WaitSlots momentarily active; yield 1 tick and retry without deadlock.
            if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
                vTaskDelay(1);
            }
            if (!infinite) {
                const TickType_t elapsed = xTaskGetTickCount() - start_tick;
                if (elapsed >= timeout_ticks) {
                    return EBUSY;
                }
            }
            continue;
        }

        TickType_t wait_now = portMAX_DELAY;
        if (!infinite) {
            const TickType_t elapsed = xTaskGetTickCount() - start_tick;
            wait_now = (elapsed >= timeout_ticks) ? 0 : (timeout_ticks - elapsed);
        }

        const BaseType_t got = xSemaphoreTake(slot->sem, wait_now);

        portENTER_CRITICAL(&s_lock);
        if (slot->handed_off) {
            if (got == pdTRUE) {
                return_wait_slot_locked(slot);
                portEXIT_CRITICAL(&s_lock);
                return 0;
            }
            // Ownership was handed off right as timeout fired; drain the in-flight Give before reusing slot.
            portEXIT_CRITICAL(&s_lock);
            xSemaphoreTake(slot->sem, portMAX_DELAY);
            portENTER_CRITICAL(&s_lock);
            return_wait_slot_locked(slot);
            portEXIT_CRITICAL(&s_lock);
            return 0;
        }

        // Timed out before handoff: unlink slot from cm's FIFO wait queue while holding s_lock.
        WaitSlot *prev = nullptr;
        WaitSlot *cur = cm->wait_head;
        while (cur != nullptr && cur != slot) {
            prev = cur;
            cur = cur->next;
        }
        if (cur == slot) {
            if (prev != nullptr) {
                prev->next = slot->next;
            } else {
                cm->wait_head = slot->next;
            }
            if (cm->wait_tail == slot) {
                cm->wait_tail = prev;
            }
        }
        return_wait_slot_locked(slot);
        portEXIT_CRITICAL(&s_lock);
        return EBUSY;
    }
}

int compact_unlock(CompactMutex *cm)
{
    const TaskHandle_t self = current_owner_token();
    WaitSlot *wake_slot = nullptr;

    portENTER_CRITICAL(&s_lock);
    if (cm->owner == nullptr) {
        portEXIT_CRITICAL(&s_lock);
        return EPERM;
    }
    if ((cm->type == PTHREAD_MUTEX_RECURSIVE || cm->type == PTHREAD_MUTEX_ERRORCHECK) &&
            cm->owner != self) {
        portEXIT_CRITICAL(&s_lock);
        return EPERM;
    }
    if (cm->rec_count > 1) {
        --cm->rec_count;
        portEXIT_CRITICAL(&s_lock);
        return 0;
    }

    wake_slot = cm->wait_head;
    if (wake_slot != nullptr) {
        cm->wait_head = wake_slot->next;
        if (cm->wait_head == nullptr) {
            cm->wait_tail = nullptr;
        }
        wake_slot->next = nullptr;
        cm->owner = wake_slot->waiter;
        cm->rec_count = 1;
        wake_slot->handed_off = true;
    } else {
        cm->owner = nullptr;
        cm->rec_count = 0;
    }
    portEXIT_CRITICAL(&s_lock);

    if (wake_slot != nullptr) {
        xSemaphoreGive(wake_slot->sem);
    }
    return 0;
}

} // namespace

extern "C" {
int __real_pthread_mutex_destroy(pthread_mutex_t *mutex);
int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
int __real_pthread_mutex_trylock(pthread_mutex_t *mutex);
int __real_pthread_mutex_timedlock(pthread_mutex_t *mutex, const struct timespec *timeout);
int __real_pthread_mutex_unlock(pthread_mutex_t *mutex);
}

extern "C" int __wrap_pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr)
{
    int type = PTHREAD_MUTEX_NORMAL;

    if (mutex == nullptr) {
        return EINVAL;
    }

    if (attr != nullptr) {
        if (!attr->is_initialized || !is_supported_mutex_type(attr->type)) {
            return EINVAL;
        }
        type = attr->type;
    }

    if (type == PTHREAD_MUTEX_NORMAL) {
        // Defer allocation until first lock so unused/cold std::mutex & boost::mutex instances
        // consume 0 B of SRAM, while locked mutexes use a 16 B internal-SRAM CompactMutex.
        __atomic_store_n(mutex, static_cast<pthread_mutex_t>(PTHREAD_MUTEX_INITIALIZER), __ATOMIC_RELEASE);
        return 0;
    }

    CompactMutex *cm = alloc_compact_mutex(type);
    if (cm == nullptr) {
        return ENOMEM;
    }
    __atomic_store_n(mutex, encode_handle(cm), __ATOMIC_RELEASE);
    return 0;
}

extern "C" int __wrap_pthread_mutex_destroy(pthread_mutex_t *mutex)
{
    CompactMutex *cm = nullptr;
    const int r = resolve_mutex(mutex, false, &cm);
    if (r == -1) {
        return __real_pthread_mutex_destroy(mutex);
    }
    if (r != 0) {
        return r;
    }
    if (cm == nullptr) {
        // Static/lazy mutex that was never locked.
        return 0;
    }

    bool busy = false;
    portENTER_CRITICAL(&s_lock);
    busy = (cm->owner != nullptr || cm->wait_head != nullptr);
    portEXIT_CRITICAL(&s_lock);
    if (busy) {
        return EBUSY;
    }

    free_compact_mutex(cm);
    __atomic_store_n(mutex, static_cast<pthread_mutex_t>(0), __ATOMIC_RELEASE);
    return 0;
}

extern "C" int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex)
{
    CompactMutex *cm = nullptr;
    const int r = resolve_mutex(mutex, true, &cm);
    if (r == -1) {
        return __real_pthread_mutex_lock(mutex);
    }
    if (r != 0) {
        return r;
    }
    return compact_lock(cm, portMAX_DELAY);
}

extern "C" int __wrap_pthread_mutex_trylock(pthread_mutex_t *mutex)
{
    CompactMutex *cm = nullptr;
    const int r = resolve_mutex(mutex, true, &cm);
    if (r == -1) {
        return __real_pthread_mutex_trylock(mutex);
    }
    if (r != 0) {
        return r;
    }
    return compact_lock(cm, 0);
}

extern "C" int __wrap_pthread_mutex_timedlock(pthread_mutex_t *mutex, const struct timespec *timeout)
{
    if (timeout == nullptr || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000L) {
        return EINVAL;
    }
    CompactMutex *cm = nullptr;
    const int r = resolve_mutex(mutex, true, &cm);
    if (r == -1) {
        return __real_pthread_mutex_timedlock(mutex, timeout);
    }
    if (r != 0) {
        return r;
    }

    struct timespec currtime {};
    clock_gettime(CLOCK_REALTIME, &currtime);
    const int64_t diff_ns = (static_cast<int64_t>(timeout->tv_sec) - static_cast<int64_t>(currtime.tv_sec)) * 1000000000LL +
                            (static_cast<int64_t>(timeout->tv_nsec) - static_cast<int64_t>(currtime.tv_nsec));
    TickType_t tmo = 0;
    if (diff_ns > 0) {
        const int64_t diff_ms = (diff_ns + 999999LL) / 1000000LL;
        const int64_t ticks = (diff_ms + portTICK_PERIOD_MS - 1) / portTICK_PERIOD_MS + 1;
        tmo = (ticks >= static_cast<int64_t>(portMAX_DELAY))
                  ? (portMAX_DELAY - 1)
                  : static_cast<TickType_t>(ticks);
    }

    const int res = compact_lock(cm, tmo);
    return (res == EBUSY) ? ETIMEDOUT : res;
}

extern "C" int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    CompactMutex *cm = nullptr;
    const int r = resolve_mutex(mutex, false, &cm);
    if (r == -1) {
        return __real_pthread_mutex_unlock(mutex);
    }
    if (r != 0) {
        return r;
    }
    if (cm == nullptr) {
        return EPERM;
    }
    return compact_unlock(cm);
}

#endif // ESP_PLATFORM
