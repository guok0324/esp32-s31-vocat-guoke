#pragma once

#include <cstdint>
#include <ctime>

namespace watch_clock {

enum class Source : uint8_t {
    Unset = 0,
    Manual,
    LocalWeb,
    Cloud,
    Sntp,
};

constexpr int64_t kMinValidEpoch = 1700000000LL;
constexpr int64_t kMaxValidEpoch = 4102444800LL;

inline bool valid_epoch(int64_t epoch)
{
    return epoch > kMinValidEpoch && epoch < kMaxValidEpoch;
}

inline bool is_leap_year(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

inline int days_in_month(int year, int month)
{
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 30;
    if (month == 2 && is_leap_year(year)) return 29;
    return kDays[month - 1];
}

inline bool should_accept_time(Source current, Source incoming, bool force)
{
    if (incoming == Source::Unset) return false;
    if (force || current == Source::Unset) return true;
    return static_cast<uint8_t>(incoming) >= static_cast<uint8_t>(current);
}

inline const char *uncalibrated_status_text(bool wifi_connected, bool internet_offline)
{
    return (!wifi_connected || internet_offline) ? "无网络连接" : "时间同步中";
}

inline const char *source_label_for(Source src)
{
    switch (src) {
    case Source::Sntp:     return "网络";
    case Source::Cloud:    return "云端";
    case Source::LocalWeb: return "网页";
    case Source::Manual:   return "手动";
    default:               return "未校准";
    }
}

#ifndef VOCAT_CLOCK_SYNC_HOST_TEST
/* True iff OS wall clock has been calibrated (SNTP, Cloud, LocalWeb, or Manual). */
bool is_calibrated();

/* Returns the highest/current calibration source (auto-detects SNTP jumps). */
Source source();

/* Human-readable Chinese label for the current calibration source. */
const char *source_label();

/* Status string shown in place of wall clock when uncalibrated ("无网络连接" or "时间同步中"). */
const char *offline_status_label();

/* Apply a calibrated epoch timestamp, call settimeofday(), and trigger unsynced media backfill. */
bool apply_time(std::time_t epoch, Source src, bool force = false);
#endif

}  // namespace watch_clock
