#include "i2c_probe.hpp"

#include <cstdint>
#include <initializer_list>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "brookesia/hal_adaptor/board_manager.h"

namespace diag {
namespace {

constexpr auto kCameraEnable = GPIO_NUM_10;

void read_bmi270(i2c_master_bus_handle_t bus, const char *tag)
{
    ESP_LOGI(tag, "CAM_EN=%d SDA=%d SCL=%d, touch 0x15=%s, fuel 0x55=%s",
             gpio_get_level(kCameraEnable), gpio_get_level(GPIO_NUM_1), gpio_get_level(GPIO_NUM_0),
             esp_err_to_name(i2c_master_probe(bus, 0x15, 30)), esp_err_to_name(i2c_master_probe(bus, 0x55, 30)));
    for (uint8_t address : {0x68, 0x69}) {
        const auto ack = i2c_master_probe(bus, address, 30);
        for (uint32_t speed : {50000u, 100000u, 400000u}) {
            i2c_device_config_t device{};
            device.dev_addr_length = I2C_ADDR_BIT_LEN_7;
            device.device_address = address;
            device.scl_speed_hz = speed;
            i2c_master_dev_handle_t sensor = nullptr;
            const auto added = i2c_master_bus_add_device(bus, &device, &sensor);
            if (added != ESP_OK) {
                ESP_LOGE(tag, "0x%02x %luHz add: %s", address, (unsigned long)speed, esp_err_to_name(added));
                continue;
            }
            unsigned good = 0, matches = 0;
            uint8_t chip_id = 0;
            esp_err_t result = ESP_FAIL;
            for (int i = 0; i < 5; ++i) {
                constexpr uint8_t chip_id_register = 0;
                chip_id = 0;
                result = i2c_master_transmit_receive(sensor, &chip_id_register, 1, &chip_id, 1, 30);
                good += result == ESP_OK;
                matches += result == ESP_OK && chip_id == 0x24;
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            ESP_LOGI(tag, "0x%02x %luHz ACK=%s reads=%u/5 matches=%u/5 last=%s id=0x%02x",
                     address, (unsigned long)speed, esp_err_to_name(ack), good, matches, esp_err_to_name(result), chip_id);
            i2c_master_bus_rm_device(sensor);
        }
    }
}

}  // namespace

void check_bmi270_before_board_init()
{
    constexpr const char *tag = "BmiEarly";
    if (gpio_set_level(kCameraEnable, 1) != ESP_OK ||
        gpio_set_direction(kCameraEnable, GPIO_MODE_INPUT_OUTPUT) != ESP_OK ||
        gpio_get_level(kCameraEnable) != 1) {
        ESP_LOGE(tag, "Camera rail enable did not read high");
        return;
    }
    // No camera driver has been opened yet. The board manager takes over GPIO10 at init.
    vTaskDelay(pdMS_TO_TICKS(240));

    i2c_master_bus_config_t config{};
    config.i2c_port = I2C_NUM_0;
    config.sda_io_num = GPIO_NUM_1;
    config.scl_io_num = GPIO_NUM_0;
    config.clk_source = I2C_CLK_SRC_DEFAULT;
    config.glitch_ignore_cnt = 7;
    i2c_master_bus_handle_t bus = nullptr;
    const auto bus_result = i2c_new_master_bus(&config, &bus);
    if (bus_result != ESP_OK) {
        ESP_LOGE(tag, "Cannot initialize test bus: %s", esp_err_to_name(bus_result));
        return;
    }

    read_bmi270(bus, tag);
    const auto removed = i2c_del_master_bus(bus);
    ESP_LOGI(tag, "test bus released: %s", esp_err_to_name(removed));
}

void check_bmi270_after_device_init()
{
    constexpr const char *tag = "BmiBoardBus";
    if (gpio_get_level(kCameraEnable) != 1) {
        ESP_LOGW(tag, "Camera rail enable no longer reads high; skipping probe");
        return;
    }
    void *raw_bus = nullptr;
    if (brookesia_hal_board_manager_get_periph_handle("i2c_master", &raw_bus) != ESP_OK || raw_bus == nullptr) {
        ESP_LOGW(tag, "No board manager I2C handle; skipping probe");
        return;
    }
    read_bmi270(static_cast<i2c_master_bus_handle_t>(raw_bus), tag);
}

void run_i2c_probe()
{
    constexpr const char *tag = "I2CProbe";
    void *raw_bus = nullptr;
    if (brookesia_hal_board_manager_get_periph_handle("i2c_master", &raw_bus) != ESP_OK || raw_bus == nullptr) {
        ESP_LOGW(tag, "No shared I2C bus available");
        return;
    }
    auto bus = static_cast<i2c_master_bus_handle_t>(raw_bus);
    constexpr uint8_t addresses[] = {0x10, 0x15, 0x55, 0x68};
    for (uint8_t address : addresses) {
        const esp_err_t result = i2c_master_probe(bus, address, 20);
        ESP_LOGI(tag, "Address 0x%02x: %s%s", address, esp_err_to_name(result),
                 address == 0x68 ? " (shared SC101IOT/BMI270 address)" : "");
    }
}

}  // namespace diag
