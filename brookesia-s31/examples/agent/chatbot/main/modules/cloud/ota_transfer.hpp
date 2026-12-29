#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace watch_ota {

enum class Response { Reject, Replace, Append };

// Only append at the exact requested offset. In particular, a 200 response
// to a Range request starts a new file and a new digest.
constexpr Response response(int status, int64_t length, bool chunked, bool matching_range,
                            size_t offset, size_t expected)
{
    if (!expected || offset >= expected || length < 0) return Response::Reject;
    if (status == 200 && (length == static_cast<int64_t>(expected) || (chunked && length == 0)))
        return Response::Replace;
    if (status == 206 && offset && matching_range && length == static_cast<int64_t>(expected - offset))
        return Response::Append;
    return Response::Reject;
}

constexpr bool request_ramp(int attempt, bool expanded, bool music, bool camera)
{
    return attempt == 0 && expanded && !music && !camera;
}

// Sample at most twice a second. Ignore song startup and normal end-of-song
// drain. Limit voluntary reconnects independently of transport errors.
struct AudioPriority {
    unsigned yields = 0;
    unsigned slow = 0;
    bool primed = false;
    bool range_supported = true;
    uint32_t epoch = 0;

    constexpr bool sample(uint32_t session, bool streaming, uint32_t buffered, uint32_t kbps,
                          size_t remaining)
    {
        if (session != epoch || !streaming) {
            epoch = session;
            primed = false;
            slow = 0;
        }
        if (!streaming || !range_supported || yields >= 2 || remaining < 256 * 1024) return false;
        if (buffered >= 80 * 1024) primed = true;
        if (!primed || buffered >= 64 * 1024 || kbps >= 64) {
            slow = 0;
            return false;
        }
        if (++slow < 2) return false;
        ++yields;
        slow = 0;
        primed = false;
        return true;
    }
};

constexpr bool trickling(size_t received, int64_t read_us)
{
    return read_us >= 8000000 && received * 1000000ULL < 3ULL * 1024 * read_us;
}

constexpr bool retry_slow_link(int attempt, size_t received, int64_t read_us, size_t remaining,
                               unsigned stalled_windows)
{
    if (!remaining || read_us < 8000000) return false;
    if (attempt == 0) return received * 1000000ULL < 12ULL * 1024 * read_us;
    return (attempt == 1 || attempt == 2) && remaining > 64 * 1024 &&
           stalled_windows >= 2 && trickling(received, read_us);
}

// Version numbers, not a build/upload timestamp, define the 4.3.1
// migration boundary. 4.3.1 prereleases still use the old layout.
constexpr bool layout_accepts(std::string_view version, bool expanded)
{
    if (!version.empty() && (version.front() == 'v' || version.front() == 'V')) version.remove_prefix(1);
    constexpr unsigned bridge[] = {4, 3, 1};
    int order = 0;
    for (int i = 0; i < 3; ++i) {
        if (version.empty() || version.front() < '0' || version.front() > '9') return false;
        unsigned value = 0;
        while (!version.empty() && version.front() >= '0' && version.front() <= '9') {
            if (value > 99999) return false;
            value = value * 10 + static_cast<unsigned>(version.front() - '0');
            version.remove_prefix(1);
        }
        if (!order && value != bridge[i]) order = value < bridge[i] ? -1 : 1;
        if (i == 2) break;
        if (version.empty() || version.front() != '.') return false;
        version.remove_prefix(1);
    }
    if (!version.empty()) {
        if (version.size() < 2 || (version.front() != '-' && version.front() != '.')) return false;
        if (!order) order = -1;
    }
    return expanded ? order >= 0 : order <= 0;
}

constexpr bool valid_release(std::string_view version, std::string_view digest, size_t bytes)
{
    return !version.empty() && version.size() < 32 &&
           version.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-_") ==
               std::string_view::npos &&
           digest.size() == 64 && digest.find_first_not_of("0123456789abcdefABCDEF") == std::string_view::npos &&
           bytes >= 65536;
}

} // namespace watch_ota
