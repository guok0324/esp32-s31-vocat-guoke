// Host regression. Build with C++17 or newer.
#include "../brookesia-s31/examples/agent/chatbot/main/modules/media/music_sleep_timer.hpp"
#include <cassert>
#include <cstdio>

int main()
{
    media::detail::MusicSleepTimer timer;
    constexpr int64_t start = 5000000000LL;
    constexpr int64_t minute = 60000000LL;
    assert(!timer.armed() && !timer.pending(1));
    timer.set(1, start);
    assert(timer.remaining(start) == 60);
    assert(timer.remaining(start + 999999) == 60);
    assert(timer.remaining(start + minute - 1) == 1);
    assert(timer.remaining(start + minute) == 0);

    // Resetting or cancelling must also invalidate an old scheduled tick.
    timer.set(15, start + minute - 1);
    timer.expire(start + minute, 3);
    assert(timer.armed() && timer.generation() == 0);
    timer.set(0, start + minute);
    timer.expire(start + 20 * minute, 3);
    assert(!timer.armed() && !timer.pending(3) && timer.generation() == 0);

    // A change of song before the deadline must not cancel the countdown.
    timer.set(10, start);
    timer.expire(start + 9 * minute, 4);
    assert(!timer.pending(4));
    timer.expire(start + 10 * minute, 5);
    assert(!timer.armed() && timer.pending(5) && timer.generation() == 1);
    // Calls can delay the stop. It may only target the song at expiration.
    timer.expire(start + 11 * minute, 6);
    assert(timer.pending(5) && !timer.pending(6) && timer.generation() == 1);
    timer.set(30, start + 11 * minute);
    assert(!timer.pending(5) && timer.remaining(start + 11 * minute) == 1800);
    timer.set(std::numeric_limits<unsigned>::max(), start);
    assert(timer.remaining(start) == std::numeric_limits<unsigned>::max() / 60 * 60);
    std::puts("Music sleep timer regression passed");
}
