// SPDX-License-Identifier: CC0-1.0
#pragma once
#include <cstdint>

namespace battery {
// Only feed complete samples. FC can remain set after unplug and voltage
// alone can give 100% during a charge, so neither is a plug signal.
struct ChargeSession {
    uint32_t serial = 0;
    bool powered = false;
    bool full = false;
    bool weak = false;
    bool dropping = false;

    uint32_t sample(int ma, int mv, bool discharging, int soc, bool fc)
    {
        const bool rising = ma > 15;
        const bool taper = !discharging && ma >= -5 && mv >= 3950;
        if (!rising && !taper) {
            weak = false;
            if (ma < -15 || dropping) powered = full = false;
            dropping = true;
            return powered ? serial : 0;
        }
        dropping = false;
        // At full charge current can be zero. Confirm that ambiguous
        // case on a second sample, but show unambiguous charging at once.
        if (!powered && !rising && !weak) {
            weak = true;
            return 0;
        }
        const bool complete = soc == 100 || (fc && soc >= 98 && ma <= 15);
        if (!powered || (complete && !full)) {
            if (!++serial) ++serial;
            full = complete;
        }
        powered = true;
        return serial;
    }
};
} // namespace battery
