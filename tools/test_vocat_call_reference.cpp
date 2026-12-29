// Build with cl /std:c++20 /EHsc /O2 tools/test_vocat_call_reference.cpp
#include "../brookesia-s31/examples/agent/chatbot/main/modules/audio/call_reference.hpp"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>
using Ref = watch_audio::CallReference;
int main() {
    std::mt19937 rnd(4314);
    std::vector<int16_t> pcm(200 * Ref::N);
    for (auto &s : pcm) s = (int(rnd() % 20001) - 10000);
    for (int lag : {115, 320, 683, 1019, 1597}) {
        Ref history;
        Ref::Frame reference{}, mic{}, out{};
        assert(!history.align(mic, 0, out));
        int good = 0, mixed = 0, false_mix = 0;
        for (int i = 0; i < 200; ++i) {
            int64_t end = 1000000 + i * 20000;
            for (int j = 0; j < Ref::N; ++j) {
                const int k = i * Ref::N + j;
                reference[j] = pcm[k];
                mic[j] = int16_t((k < lag ? 0 : -pcm[k-lag] / 4) +
                    (i >= 80 && i < 95 ? (int(rnd()%20001) - 10000) : 0));
            }
            history.accepted(reference, end);
            if (history.align(mic, end + 1000 + int(rnd()%1001) - 500, out)) {
                if (i > 14) {
                    bool exact = true;
                    for (int j=0; j<Ref::N; ++j)
                        exact &= out[j] == pcm[i*Ref::N+j-lag+64]*3/4;
                    good += exact;
                    if (i>=80 && i<95) mixed += history.double_talk();
                    else false_mix += history.double_talk();
                }
            }
        }
        std::printf("lag=%d aligned=%d/185 mixed=%d/15 false_mix=%d\n",lag,good,mixed,false_mix);
        assert(good >= 180 && mixed >= 13 && !false_mix);
        assert(!history.align(mic, 5500000, out));
        for (auto s:out) assert(!s);
        reference.fill(0);
        history.accepted(reference, 5520000);
        assert(!history.align(mic, 5520000, out));
    }
    Ref clean;
    Ref::Frame mic{}, ref{}, far{};
    for (int i=0; i<250; ++i) {
        for (auto &x:mic) x=int(rnd()%64000)-32000;
        for (auto &x:far) x=int(rnd()%64000)-32000;
        clean.accepted(far,(i+1)*20000);
        assert(!clean.align(mic,(i+1)*20000,ref));
    }
    std::printf("no false locks; workspace=%zu\n",sizeof(Ref));
}
