/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <string_view>
#include <vector>

namespace media_sort {

constexpr bool valid_media_time(std::time_t value)
{
    return value > 1700000000 && value < 4102444800LL;
}

inline std::string_view basename_view(std::string_view path_or_name)
{
    const size_t slash = path_or_name.find_last_of("/\\");
    return slash == std::string_view::npos ? path_or_name : path_or_name.substr(slash + 1);
}

/* Parse monotonic camera capture sequence from `p_<digits>.*` (photos) or `rec_<digits>.*` (videos). */
inline uint64_t parse_camera_sequence(std::string_view path_or_name, bool is_video)
{
    const std::string_view name = basename_view(path_or_name);
    const std::string_view prefix = is_video ? std::string_view("rec_") : std::string_view("p_");
    if (name.size() <= prefix.size()) return 0;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(name[i])) !=
            static_cast<unsigned char>(prefix[i])) {
            return 0;
        }
    }
    const size_t dot = name.find('.', prefix.size());
    const size_t end = (dot == std::string_view::npos) ? name.size() : dot;
    if (end <= prefix.size()) return 0;

    uint64_t value = 0;
    for (size_t i = prefix.size(); i < end; ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (!std::isdigit(c)) return 0;
        if (value > (UINT64_MAX - 9U) / 10U) return 0;
        value = value * 10U + static_cast<uint64_t>(c - '0');
    }
    return value;
}

namespace detail {

inline bool parse_digits(std::string_view s, size_t pos, size_t count, int &out)
{
    if (pos + count > s.size()) return false;
    int v = 0;
    for (size_t i = 0; i < count; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[pos + i]);
        if (!std::isdigit(c)) return false;
        v = v * 10 + static_cast<int>(c - '0');
    }
    out = v;
    return true;
}

inline bool is_sep(char c)
{
    return c == '_' || c == '-' || c == ' ' || c == 'T' || c == 't' || c == ':';
}

inline std::time_t build_local_media_time(int year, int mon, int mday, int hour, int min, int sec)
{
    if (year < 2024 || year > 2099 || mon < 1 || mon > 12 || mday < 1 || mday > 31 ||
        hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 59) {
        return 0;
    }
    struct tm tm_v{};
    tm_v.tm_year = year - 1900;
    tm_v.tm_mon = mon - 1;
    tm_v.tm_mday = mday;
    tm_v.tm_hour = hour;
    tm_v.tm_min = min;
    tm_v.tm_sec = sec;
    tm_v.tm_isdst = -1;
    const std::time_t t = std::mktime(&tm_v);
    if (!valid_media_time(t)) return 0;
    if (tm_v.tm_year != year - 1900 || tm_v.tm_mon != mon - 1 || tm_v.tm_mday != mday) {
        return 0;
    }
    return t;
}

} // namespace detail

/* Extract local capture timestamp from common date-named media files when filesystem mtime is invalid.
 * Supports `YYYYMMDD[_-]HHMMSS` and `YYYY-MM-DD[_ T-]HH[:_-]MM[:_-]SS` anywhere in the basename. */
inline std::time_t parse_filename_media_time(std::string_view path_or_name)
{
    const std::string_view name = basename_view(path_or_name);
    for (size_t i = 0; i + 14 <= name.size(); ++i) {
        if (i > 0 && std::isdigit(static_cast<unsigned char>(name[i - 1]))) continue;
        int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;

        /* Compact: YYYYMMDD[sep?]HHMMSS */
        if (detail::parse_digits(name, i, 4, y) &&
            detail::parse_digits(name, i + 4, 2, mo) &&
            detail::parse_digits(name, i + 6, 2, d)) {
            size_t tpos = i + 8;
            if (tpos < name.size() && detail::is_sep(name[tpos])) ++tpos;
            if (detail::parse_digits(name, tpos, 2, hh) &&
                detail::parse_digits(name, tpos + 2, 2, mm) &&
                detail::parse_digits(name, tpos + 4, 2, ss) &&
                (tpos + 6 >= name.size() || !std::isdigit(static_cast<unsigned char>(name[tpos + 6])))) {
                if (const auto t = detail::build_local_media_time(y, mo, d, hh, mm, ss)) return t;
            }
        }

        /* Separated: YYYY-MM-DD[sep]HH[:_-]MM[:_-]SS */
        if (i + 19 <= name.size() &&
            detail::parse_digits(name, i, 4, y) &&
            detail::is_sep(name[i + 4]) &&
            detail::parse_digits(name, i + 5, 2, mo) &&
            detail::is_sep(name[i + 7]) &&
            detail::parse_digits(name, i + 8, 2, d) &&
            detail::is_sep(name[i + 10]) &&
            detail::parse_digits(name, i + 11, 2, hh) &&
            detail::is_sep(name[i + 13]) &&
            detail::parse_digits(name, i + 14, 2, mm) &&
            detail::is_sep(name[i + 16]) &&
            detail::parse_digits(name, i + 17, 2, ss) &&
            (i + 19 >= name.size() || !std::isdigit(static_cast<unsigned char>(name[i + 19])))) {
            if (const auto t = detail::build_local_media_time(y, mo, d, hh, mm, ss)) return t;
        }
    }
    return 0;
}

/* Sort photos and videos chronologically newest-first with deterministic tie-breaking and
 * sequence-anchored placement for any camera captures whose filesystem timestamp was invalid:
 *  - Dated items sort strictly by valid capture timestamp (newest-first).
 *  - Ties (e.g. two shots inside the same 2-second FAT tick) break by numeric sequence descending.
 *  - An undated capture `p_N` / `rec_N` newer than dated items in its series (`N > max_dated_seq`)
 *    sorts immediately ahead of the latest dated anchor in that series rather than dropping to the end.
 *  - An undated capture between two dated items interpolates linearly between its neighbors.
 *  - Ancient pre-SNTP captures (`N < min_dated_seq`) remain after dated items, sorted by sequence descending.
 */
template <typename T, typename GetName, typename GetIsVideo, typename GetMtime>
void sort_media_chronologically(std::vector<T> &items, GetName get_name, GetIsVideo get_is_video, GetMtime get_mtime)
{
    const size_t n = items.size();
    if (n <= 1) return;

    struct Anchor {
        uint64_t seq = 0;
        std::time_t t = 0;
    };
    std::vector<Anchor> anchors[2];
    std::vector<std::time_t> pref_max[2];
    std::vector<std::time_t> suff_min[2];

    for (size_t i = 0; i < n; ++i) {
        const bool is_vid = get_is_video(items[i]);
        const std::time_t raw_t = get_mtime(items[i]);
        if (!valid_media_time(raw_t)) continue;
        const uint64_t seq = parse_camera_sequence(get_name(items[i]), is_vid);
        if (seq > 0) {
            anchors[is_vid ? 1 : 0].push_back({seq, raw_t});
        }
    }

    for (int s = 0; s < 2; ++s) {
        auto &a = anchors[s];
        if (a.empty()) continue;
        std::sort(a.begin(), a.end(), [](const Anchor &x, const Anchor &y) {
            return x.seq != y.seq ? x.seq < y.seq : x.t < y.t;
        });
        /* Deduplicate identical sequence numbers (keep latest timestamp) */
        size_t w = 0;
        for (size_t r = 0; r < a.size(); ++r) {
            if (w > 0 && a[w - 1].seq == a[r].seq) {
                a[w - 1].t = std::max(a[w - 1].t, a[r].t);
            } else {
                a[w++] = a[r];
            }
        }
        a.resize(w);

        pref_max[s].resize(w);
        suff_min[s].resize(w);
        std::time_t cur_max = a[0].t;
        for (size_t k = 0; k < w; ++k) {
            cur_max = std::max(cur_max, a[k].t);
            pref_max[s][k] = cur_max;
        }
        std::time_t cur_min = a[w - 1].t;
        for (size_t k = w; k-- > 0;) {
            cur_min = std::min(cur_min, a[k].t);
            suff_min[s][k] = cur_min;
        }
    }

    struct SortKey {
        std::time_t sort_time = 0;
        uint8_t sort_phase = 0;
        uint64_t seq = 0;
        size_t orig_idx = 0;
    };
    std::vector<SortKey> keys(n);

    for (size_t i = 0; i < n; ++i) {
        const bool is_vid = get_is_video(items[i]);
        const std::time_t raw_t = get_mtime(items[i]);
        const std::time_t t = valid_media_time(raw_t) ? raw_t : 0;
        const uint64_t seq = parse_camera_sequence(get_name(items[i]), is_vid);

        SortKey &k = keys[i];
        k.seq = seq;
        k.orig_idx = i;

        if (t > 0) {
            k.sort_time = t;
            k.sort_phase = 0;
            continue;
        }

        const int s = is_vid ? 1 : 0;
        const auto &a = anchors[s];
        if (seq == 0 || a.empty()) {
            k.sort_time = 0;
            k.sort_phase = 0;
            continue;
        }

        const auto lb = std::lower_bound(a.begin(), a.end(), seq,
                                         [](const Anchor &x, uint64_t target) { return x.seq < target; });
        const auto ub = std::upper_bound(a.begin(), a.end(), seq,
                                         [](uint64_t target, const Anchor &x) { return target < x.seq; });
        const bool has_prev = (lb != a.begin());
        const bool has_next = (ub != a.end());

        if (has_prev && !has_next) {
            const size_t prev_idx = static_cast<size_t>((lb - a.begin()) - 1);
            k.sort_time = pref_max[s][prev_idx];
            k.sort_phase = 1;
        } else if (has_prev && has_next) {
            const size_t prev_idx = static_cast<size_t>((lb - a.begin()) - 1);
            const size_t next_idx = static_cast<size_t>(ub - a.begin());
            const std::time_t lo_t = pref_max[s][prev_idx];
            const std::time_t hi_t = std::max(lo_t, suff_min[s][next_idx]);
            const uint64_t span = a[next_idx].seq - a[prev_idx].seq;
            const uint64_t off = seq - a[prev_idx].seq;
            if (span > 0 && hi_t > lo_t) {
                const double delta = static_cast<double>(hi_t - lo_t);
                const double ratio = static_cast<double>(off) / static_cast<double>(span);
                const auto interp = static_cast<std::time_t>(delta * ratio);
                k.sort_time = lo_t + std::clamp<std::time_t>(interp, 0, hi_t - lo_t);
            } else {
                k.sort_time = lo_t;
            }
            k.sort_phase = 0;
        } else {
            k.sort_time = 0;
            k.sort_phase = 0;
        }
    }

    std::sort(keys.begin(), keys.end(), [&](const SortKey &a, const SortKey &b) {
        if (a.sort_time != b.sort_time) return a.sort_time > b.sort_time;
        if (a.sort_phase != b.sort_phase) return a.sort_phase > b.sort_phase;
        if (a.seq != b.seq) return a.seq > b.seq;
        const std::string_view na = get_name(items[a.orig_idx]);
        const std::string_view nb = get_name(items[b.orig_idx]);
        if (na != nb) return na > nb;
        return a.orig_idx < b.orig_idx;
    });

    std::vector<T> sorted;
    sorted.reserve(n);
    for (const auto &k : keys) {
        sorted.push_back(std::move(items[k.orig_idx]));
    }
    items = std::move(sorted);
}

} // namespace media_sort
