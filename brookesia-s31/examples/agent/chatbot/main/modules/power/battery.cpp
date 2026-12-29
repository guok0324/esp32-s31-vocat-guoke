/*
 * Hardware BQ27xxx Fuel Gauge (I2C 0x55) driver using Board Manager's shared i2c_master bus.
 * Supports both BQ27220 (V=0x08, I=0x14, SOC=0x2C, Status=0x0A) and
 * BQ27441/BQ27421/BQ27426/BQ27541 (V=0x04, I=0x10, SOC=0x1C, Flags=0x06) with automatic
 * chip detection and LiPo voltage-curve fallback if SOC is uninitialized.
 */
#include "battery.hpp"
#include "charge_session.hpp"

#include <algorithm>
#include <mutex>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "brookesia/hal_adaptor/board_manager.h"
#include "modules/alarm/alarm_manager.hpp"

namespace battery {
namespace {

constexpr const char *TAG = "Battery";
constexpr uint8_t kBqAddr = 0x55;
constexpr uint32_t kI2cFreqHz = 100000;
constexpr int kI2cTimeoutMs = 40;
constexpr uint32_t kRefreshPeriodMs = 1000;
ChargeSession s_charge;

enum class RegProfile : uint8_t {
    Unknown = 0,
    Bq27441, /* V=0x04, Flags=0x06, I=0x10, SOC=0x1C */
    Bq27220, /* V=0x08, Status=0x0A, I=0x14, SOC=0x2C */
};

std::mutex s_data_mutex;
std::mutex s_i2c_mutex;
std::mutex s_init_mutex;
Info s_info{};
i2c_master_dev_handle_t s_dev = nullptr;
RegProfile s_profile = RegProfile::Unknown;
TaskHandle_t s_poll_task = nullptr;
unsigned s_failed_samples = 0;

bool read_u16_le(uint8_t reg, uint16_t &out)
{
    if (s_dev == nullptr) {
        return false;
    }
    uint8_t buf[2] = {};
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, buf, 2, kI2cTimeoutMs);
    if (err != ESP_OK) {
        return false;
    }
    out = static_cast<uint16_t>(buf[0] | (static_cast<uint16_t>(buf[1]) << 8));
    return true;
}

bool read_control_u16(uint16_t subcmd, uint16_t &out)
{
    if (s_dev == nullptr) {
        return false;
    }
    uint8_t wr[3] = {
        0x00,
        static_cast<uint8_t>(subcmd & 0xFF),
        static_cast<uint8_t>((subcmd >> 8) & 0xFF),
    };
    if (i2c_master_transmit(s_dev, wr, sizeof(wr), kI2cTimeoutMs) != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(4));
    return read_u16_le(0x00, out);
}

/* Smooth LiPo open-circuit voltage lookup fallback (3300 mV -> 0%, 4200 mV -> 100%). */
int voltage_to_pct(int mv)
{
    struct Pt { int mv; int pct; };
    static constexpr Pt kCurve[] = {
        {3300, 0}, {3500, 5}, {3600, 10}, {3680, 20}, {3730, 30},
        {3770, 40}, {3810, 50}, {3860, 60}, {3920, 70}, {3990, 80},
        {4080, 90}, {4170, 100},
    };
    if (mv <= kCurve[0].mv) return 0;
    constexpr int N = sizeof(kCurve) / sizeof(kCurve[0]);
    if (mv >= kCurve[N - 1].mv) return 100;
    for (int i = 1; i < N; ++i) {
        if (mv <= kCurve[i].mv) {
            const int dm = kCurve[i].mv - kCurve[i - 1].mv;
            const int dp = kCurve[i].pct - kCurve[i - 1].pct;
            return kCurve[i - 1].pct + ((mv - kCurve[i - 1].mv) * dp) / dm;
        }
    }
    return 100;
}

bool valid_lipo_mv(uint16_t v)
{
    return v >= 2400 && v <= 4600;
}

bool sample_locked(Info &out)
{
    uint16_t v = 0, raw_i = 0, soc = 0, flags = 0;

    if (s_profile == RegProfile::Unknown) {
        /* 1. Try Control DEVICE_TYPE (0x0001) */
        uint16_t dev_id = 0;
        if (read_control_u16(0x0001, dev_id)) {
            out.device_id = dev_id;
            if (dev_id == 0x0220 || dev_id == 0x0221) {
                s_profile = RegProfile::Bq27220;
            } else if (dev_id == 0x0421 || dev_id == 0x0441 || dev_id == 0x0426 || dev_id == 0x0541) {
                s_profile = RegProfile::Bq27441;
            }
        }
        /* 2. Auto-detect by voltage register plausibility */
        if (s_profile == RegProfile::Unknown) {
            uint16_t v_441 = 0, v_220 = 0;
            const bool ok441 = read_u16_le(0x04, v_441) && valid_lipo_mv(v_441);
            const bool ok220 = read_u16_le(0x08, v_220) && valid_lipo_mv(v_220);
            if (ok220 && !ok441) {
                s_profile = RegProfile::Bq27220;
            } else if (ok441) {
                s_profile = RegProfile::Bq27441;
            } else if (ok220) {
                s_profile = RegProfile::Bq27220;
            }
        }
        ESP_LOGI(TAG, "BQ27xxx detected: dev_id=0x%04X profile=%s",
                 static_cast<unsigned>(out.device_id),
                 s_profile == RegProfile::Bq27220 ? "BQ27220" :
                 (s_profile == RegProfile::Bq27441 ? "BQ27441/421" : "Unknown"));
    }

    bool ok_v = false, ok_soc = false, ok_i = false, ok_f = false;
    if (s_profile == RegProfile::Bq27220) {
        ok_v = read_u16_le(0x08, v);
        ok_f = read_u16_le(0x0A, flags);
        ok_i = read_u16_le(0x14, raw_i);
        ok_soc = read_u16_le(0x2C, soc);
    } else {
        ok_v = read_u16_le(0x04, v);
        ok_f = read_u16_le(0x06, flags);
        ok_i = read_u16_le(0x10, raw_i);
        ok_soc = read_u16_le(0x1C, soc);
    }

    if (!ok_v || !ok_i || !ok_f || !valid_lipo_mv(v)) {
        return false;
    }

    out.present = true;
    out.valid = true;
    out.voltage_mv = static_cast<int>(v);
    out.current_ma = static_cast<int16_t>(raw_i);
    const bool real_soc = ok_soc && soc <= 100 && (soc != 0 || v <= 3500);
    const bool fc = s_profile == RegProfile::Bq27220 && (flags & 0x0200u);
    out.charge_notice = s_charge.sample(out.current_ma, v, flags & 1, real_soc ? int(soc) : -1, fc);
    out.charging = s_charge.powered;
    out.full = s_charge.full;
    out.percent = out.full ? 100 : real_soc ? int(soc) : std::min(out.charging ? 99 : 100, voltage_to_pct(v));
    return true;
}

void poll_task_fn(void *)
{
    uint32_t tick = 0;
    bool low_notified = false;
    while (true) {
        // init() has already sampled once. Do not double-count a
        // zero-current sample taken while the gauge is still settling.
        vTaskDelay(pdMS_TO_TICKS(kRefreshPeriodMs));
        refresh();
        const Info info = get();
        if (info.valid) {
            if (!info.charging && info.percent <= 15 && !low_notified) {
                low_notified = true;
                char msg[64];
                snprintf(msg, sizeof(msg), "当前电量仅剩 %d%%，请及时充电", info.percent);
                watch_alarm::AlarmManager::get_instance().push_notification("电量较低", msg, "电量");
            } else if (info.charging || info.percent >= 22) {
                low_notified = false;
            }
        }
        if ((tick++ % 60U) == 0U && info.valid) {
            ESP_LOGI(TAG, "SOC=%d%% V=%dmV I=%dmA %s (id=0x%04X)",
                     info.percent, info.voltage_mv, info.current_ma,
                     info.charging ? "CHG" : "DSG", static_cast<unsigned>(info.device_id));
        }
    }
}

}  // namespace

bool init()
{
    std::lock_guard init_lock(s_init_mutex);
    if (s_poll_task != nullptr) {
        return true;
    }

    // Board Manager and the gauge can become ready at different times. Share
    // one bounded startup budget and never delay with the I2C mutex held.
    i2c_master_bus_handle_t bus = nullptr;
    esp_err_t probe = ESP_FAIL;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        void *raw_bus = nullptr;
        const auto err = brookesia_hal_board_manager_get_periph_handle("i2c_master", &raw_bus);
        bus = err == ESP_OK ? static_cast<i2c_master_bus_handle_t>(raw_bus) : nullptr;
        if (bus) {
            probe = i2c_master_probe(bus, kBqAddr, 50);
            if (probe == ESP_OK) break;
        }
        if (attempt < 2) vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!bus) {
        ESP_LOGW(TAG, "No shared i2c_master handle; fuel gauge disabled");
        return false;
    }
    if (probe != ESP_OK) {
        ESP_LOGW(TAG, "No BQ27xxx found at 0x%02X", kBqAddr);
        return false;
    }

    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = kBqAddr;
    cfg.scl_speed_hz = kI2cFreqHz;
    {
        std::lock_guard io_lock(s_i2c_mutex);
        const esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
        if (err != ESP_OK || s_dev == nullptr) {
            ESP_LOGE(TAG, "Failed to attach BQ27xxx 0x55: %s", esp_err_to_name(err));
            s_dev = nullptr;
            return false;
        }
        s_profile = RegProfile::Unknown;
        s_failed_samples = 0;
    }

    refresh();

    const auto created = xTaskCreatePinnedToCoreWithCaps(
        poll_task_fn, "batt_poll", 3072, nullptr, 2, &s_poll_task, 0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Battery polling task could not start");
        s_poll_task = nullptr;
        std::lock_guard io_lock(s_i2c_mutex);
        i2c_master_bus_rm_device(s_dev);
        s_dev = nullptr;
        std::lock_guard data_lock(s_data_mutex);
        s_info = {};
        return false;
    }
    return true;
}

void refresh()
{
    std::lock_guard io_lock(s_i2c_mutex);
    if (s_dev == nullptr) {
        return;
    }
    Info next{};
    {
        std::lock_guard<std::mutex> lock(s_data_mutex);
        next = s_info;
    }
    if (sample_locked(next)) {
        s_failed_samples = 0;
        std::lock_guard<std::mutex> lock(s_data_mutex);
        s_info = next;
    } else if (++s_failed_samples == 3) {
        std::lock_guard data_lock(s_data_mutex);
        s_info.valid = false;
    }
}

Info get()
{
    std::lock_guard<std::mutex> lock(s_data_mutex);
    return s_info;
}

}  // namespace battery
