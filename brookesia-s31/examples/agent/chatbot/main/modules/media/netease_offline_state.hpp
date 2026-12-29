#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

namespace media::netease_offline {

struct CloudBindingState {
    bool wifi_connected = false;
    bool internet_offline = false;
    bool cloud_connected = false;
    bool bound = false;
    bool binding_verified = false;
    bool unbind_pending = false;
    int32_t binding_generation = -1;
    int32_t pending_unbind_generation = -1;
    std::string owner;
};

struct CachedProfileMeta {
    int64_t uid = 0;
    int32_t binding_generation = -2;
    std::string owner;
};

inline bool binding_active(const CloudBindingState &cloud)
{
    return cloud.bound && cloud.binding_verified && !cloud.unbind_pending && !cloud.owner.empty() &&
           cloud.binding_generation >= 0 && cloud.pending_unbind_generation < 0;
}

inline bool same_active_binding(const CloudBindingState &a, const CloudBindingState &b)
{
    return binding_active(a) && binding_active(b) &&
           a.binding_generation == b.binding_generation && a.owner == b.owner;
}

inline bool is_network_available(const CloudBindingState &cloud)
{
    return cloud.wifi_connected && !cloud.internet_offline;
}

/*
 * Accept a persisted NetEase profile from SD card iff:
 * - uid > 0, owner non-empty, binding_generation >= 0;
 * - it does NOT match a locally queued unbind generation;
 * - if cloud binding has already been verified on this boot, the device MUST be bound
 *   to the exact same owner and binding_generation;
 * - if cloud binding has NOT been verified yet (e.g. cold boot offline / Wi-Fi still connecting),
 *   accept the cached profile for offline session restoration (reconciled once cloud verifies).
 */
inline bool should_accept_cached_profile(const CloudBindingState &cloud, const CachedProfileMeta &profile)
{
    if (profile.uid <= 0 || profile.owner.empty() || profile.binding_generation < 0) return false;
    if (cloud.pending_unbind_generation >= 0 && cloud.pending_unbind_generation == profile.binding_generation) {
        return false;
    }
    if (cloud.unbind_pending) {
        return false;
    }
    if (cloud.bound) {
        return !cloud.owner.empty() &&
               profile.owner == cloud.owner &&
               profile.binding_generation == cloud.binding_generation;
    }
    if (cloud.binding_verified) {
        return false;
    }
    return true;
}

/*
 * Returns true if an active cached NetEase session in RAM must be purged immediately
 * because the cloud server confirmed an unbind, an owner/generation change, or a local unbind was queued.
 */
inline bool should_purge_cached_session(const CloudBindingState &cloud, const CachedProfileMeta &active_session)
{
    if (active_session.uid <= 0) return false;
    if (cloud.unbind_pending) return true;
    if (active_session.binding_generation >= 0 &&
        cloud.pending_unbind_generation >= 0 &&
        cloud.pending_unbind_generation == active_session.binding_generation) {
        return true;
    }
    if (!cloud.binding_verified && !cloud.bound) {
        return false;
    }
    if (!cloud.bound) {
        return true;
    }
    if (active_session.owner.empty() || active_session.binding_generation < 0) {
        return false;
    }
    return cloud.owner != active_session.owner ||
           cloud.binding_generation != active_session.binding_generation;
}

struct QueueWindow {
    int start = 0;
    int count = 0;
    int active_in_window = -1;
};

/*
 * Computes an aligned slice [start, start + count) of up to max_count tracks centered on active_idx
 * so the saved queue JSON always fits cleanly under the 32 KB cache cap while keeping the current
 * track and surrounding pages intact.
 */
inline QueueWindow compute_queue_save_window(int total, int active_idx, int max_count = 80, int align = 10)
{
    QueueWindow w{};
    if (total <= 0 || max_count <= 0) return w;
    if (align <= 0) align = 1;
    if (total <= max_count) {
        w.start = 0;
        w.count = total;
        w.active_in_window = (active_idx >= 0 && active_idx < total) ? active_idx : -1;
        return w;
    }
    const int safe_active = (active_idx >= 0 && active_idx < total) ? active_idx : 0;
    int start = std::max(0, safe_active - max_count / 2);
    start = (start / align) * align;
    const int max_start = total - max_count;
    if (start > max_start) {
        start = std::max(0, max_start);
    }
    if (safe_active < start) {
        start = (safe_active / align) * align;
    } else if (safe_active >= start + max_count) {
        start = std::min(max_start, safe_active - max_count + 1);
    }
    w.start = start;
    w.count = std::min(max_count, total - start);
    w.active_in_window = (active_idx >= 0 && active_idx < total) ? (active_idx - start) : -1;
    return w;
}

enum class PlaybackRouteDecision : uint8_t {
    PlayDownload = 0,
    PlayCache,
    PlayOnline,
    OfflineUncached,
    CloudConnecting,
    NeedBind,
};

inline PlaybackRouteDecision classify_playback_route(bool has_download,
                                                     bool has_cache,
                                                     const CloudBindingState &cloud)
{
    if (has_download) return PlaybackRouteDecision::PlayDownload;
    if (has_cache) return PlaybackRouteDecision::PlayCache;
    if (!is_network_available(cloud)) return PlaybackRouteDecision::OfflineUncached;
    if (binding_active(cloud)) return PlaybackRouteDecision::PlayOnline;
    if (cloud.binding_verified) return PlaybackRouteDecision::NeedBind;
    return PlaybackRouteDecision::CloudConnecting;
}

enum class OnlineFeatureDecision : uint8_t {
    Allowed = 0,
    Offline,
    CloudConnecting,
    NeedBind,
    NeedLogin,
};

inline OnlineFeatureDecision classify_online_feature(const CloudBindingState &cloud, bool logged_in)
{
    if (!is_network_available(cloud)) return OnlineFeatureDecision::Offline;
    if (!binding_active(cloud)) {
        return cloud.binding_verified ? OnlineFeatureDecision::NeedBind
                                      : OnlineFeatureDecision::CloudConnecting;
    }
    if (!logged_in) return OnlineFeatureDecision::NeedLogin;
    return OnlineFeatureDecision::Allowed;
}

}  // namespace media::netease_offline
