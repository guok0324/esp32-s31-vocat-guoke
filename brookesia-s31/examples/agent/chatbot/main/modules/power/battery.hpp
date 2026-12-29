/*
 * Hardware BQ27xxx Fuel Gauge (I2C 0x55) driver using Board Manager's shared i2c_master bus.
 */
#pragma once

#include <cstdint>

namespace battery {

struct Info {
    bool present = false;
    bool valid = false;
    bool charging = false;
    bool full = false;
    uint32_t charge_notice = 0; // nonzero while powered, changes once on plug and on full
    int percent = -1;       /* 0..100, or -1 if unknown */
    int voltage_mv = 0;     /* millivolts */
    int current_ma = 0;     /* signed milliamps (>0 charging, <0 discharging) */
    uint16_t device_id = 0; /* BQ27xxx Control DEVICE_TYPE */
};

/* Probe 0x55 on shared Board Manager i2c_master bus and start 1s background refresh. */
bool init();

/* Force an immediate I2C read (safe from non-ISR tasks). */
void refresh();

/* Lock-protected, non-blocking snapshot of the latest battery telemetry (<1 us). */
Info get();

}  // namespace battery
