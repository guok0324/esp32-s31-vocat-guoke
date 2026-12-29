// Host regression: compile as C++17 or newer. Uses the firmware decision code.
#include "../brookesia-s31/examples/agent/chatbot/main/modules/cloud/ota_transfer.hpp"
#include <cassert>
#include <cstdio>
#include <string>

static size_t test_transfer(size_t size)
{
    using namespace watch_ota;
    const std::string sha(64, 'a');
    AudioPriority audio{};
    assert(!audio.sample(1, true, 16000, 16, size));
    assert(!audio.sample(1, true, 90000, 128, size));
    assert(!audio.sample(1, true, 50000, 16, size));
    assert(!audio.sample(1, true, 51000, 64, size));
    assert(!audio.sample(1, true, 51000, 16, size));
    assert(!audio.sample(2, true, 40000, 0, size));
    for (unsigned i = 0; i < 3; ++i) {
        assert(!audio.sample(2, true, 81920, 96, size));
        assert(!audio.sample(2, true, 65536, 0, size));
        assert(!audio.sample(2, true, 49000, 32, size));
        assert(audio.sample(2, true, 42000, 32, size) == (i < 2));
    }
    assert(audio.yields == 2);
    audio = {};
    assert(!audio.sample(2, true, 90000, 128, size));
    for (int i = 0; i < 4; ++i) assert(!audio.sample(2, true, 40000, 31, 131072));
    audio.range_supported = false;
    for (int i = 0; i < 4; ++i) assert(!audio.sample(2, true, 40000, 31, size));
    for (bool expanded : {true, false}) {
        assert(layout_accepts("4.3.1", expanded));
        assert(layout_accepts("4.3.1-beta.1", expanded) != expanded);
        assert(layout_accepts("4.2.6-beta.7", expanded) != expanded);
        assert(layout_accepts("v4.3.3-beta.1", expanded) == expanded);
        assert(layout_accepts("4.3.10", expanded) == expanded);
        assert(layout_accepts("5.0.0", expanded) == expanded);
        assert(!layout_accepts("4.3", expanded));
        assert(!layout_accepts("4.3.3-", expanded));
        assert(!layout_accepts("4.3.3beta", expanded));
    }
    assert(valid_release("4.3.2", sha, size));
    assert(valid_release("4.3.3-beta.1", sha, size));
    assert(!valid_release("4.3.3\n", sha, size));
    assert(!valid_release("4.3.3", sha.substr(1), size));
    assert(!valid_release("4.3.3", std::string(64, 'z'), size));
    assert(!valid_release("4.3.3", sha, 65535));
    for (int attempt = 0; attempt < 4; ++attempt) {
        for (int bits = 0; bits < 8; ++bits) {
            assert(request_ramp(attempt, bits & 1, bits & 2, bits & 4) == (!attempt && bits == 1));
        }
        assert(!retry_slow_link(attempt, 1, 7999999, size, 3));
        assert(!retry_slow_link(attempt, 1, 8000000, 0, 3));
        assert(!retry_slow_link(attempt, 98304, 8000000, size, 3));
        assert(retry_slow_link(attempt, 98303, 8000000, size, 0) == (attempt == 0));
        assert(retry_slow_link(attempt, 8192, 8000000, size, 1) == (attempt == 0));
        assert(retry_slow_link(attempt, 8192, 8000000, size, 2) == (attempt < 3));
        assert(retry_slow_link(attempt, 8192, 8000000, 65536, 3) == (attempt == 0));
        assert(!trickling(24576, 8000000));
        assert(trickling(24575, 8000000));
    }
    size_t checks = 0;
    auto test = [&](size_t offset) {
        const int64_t rest = size - offset;
        // Suffix GET, ignored Range and chunked fallbacks must never mix bytes.
        assert(response(206, rest, false, true, offset, size) == Response::Append);
        assert(response(200, size, false, false, offset, size) == Response::Replace);
        assert(response(200, 0, true, false, offset, size) == Response::Replace);
        assert(response(200, rest, false, true, offset, size) == Response::Reject);
        assert(response(200, -1, true, false, offset, size) == Response::Reject);
        assert(response(200, 0, false, false, offset, size) == Response::Reject);
        assert(response(206, rest, false, false, offset, size) == Response::Reject);
        assert(response(206, rest - 1, false, true, offset, size) == Response::Reject);
        assert(response(206, rest + 1, false, true, offset, size) == Response::Reject);
        for (int status : {0, 301, 401, 403, 404, 410, 416, 500, 503})
            assert(response(status, rest, false, true, offset, size) == Response::Reject);
        ++checks;
    };
    for (size_t i = 1; i < size; ++i) test(i);
    assert(response(206, size, false, true, 0, size) == Response::Reject);
    assert(response(206, 0, false, true, size, size) == Response::Reject);
    assert(response(206, 1, false, true, size + 1, size) == Response::Reject);
    assert(response(200, size, false, false, 0, size) == Response::Replace);
    return checks;
}

int main()
{
    // Download-only bench payload, 4.3.2, 4.3.3-beta.1 and the largest expanded image.
    for (size_t size : {11530320u, 11855696u, 11874496u, 0xbc0000u}) {
        std::printf("%zu-byte image: passed %zu interrupted offsets, 18 cases per offset.\n",
                    size, test_transfer(size));
    }
}
