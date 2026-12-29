/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/gui_lvgl/display_source.hpp"
#include "brookesia/gui_lvgl/backend.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/lib_utils/function_guard.hpp"
#include "brookesia/service_display.hpp"
#include "brookesia/service_manager/service/manager.hpp"
#include "port/private/multi_touch_pointer.hpp"
#include "port/private/threading.hpp"
#include "private/utils.hpp"

namespace esp_brookesia::gui::lvgl {
namespace {

using DisplayService = service::Display;
using PixelFormat = DisplayService::PixelFormat;

constexpr uint8_t DOUBLE_FRAME_BUFFER_COUNT = 2;
constexpr uint8_t TRIPLE_FRAME_BUFFER_COUNT = 3;

size_t bytes_per_pixel(PixelFormat pixel_format)
{
    switch (pixel_format) {
    case PixelFormat::RGB565:
        return 2;
    case PixelFormat::RGB888:
        return 3;
    default:
        return 0;
    }
}

esp_lv_adapter_tear_avoid_mode_t select_tear_avoid_mode(uint8_t frame_buffer_count)
{
    if (frame_buffer_count >= TRIPLE_FRAME_BUFFER_COUNT) {
        return ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL;
    }
    if (frame_buffer_count == DOUBLE_FRAME_BUFFER_COUNT) {
        return ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT;
    }

    return ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE;
}

const char *tear_avoid_mode_to_name(esp_lv_adapter_tear_avoid_mode_t mode)
{
    switch (mode) {
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE:
        return "NONE";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_FULL:
        return "DOUBLE_FULL";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_FULL:
        return "TRIPLE_FULL";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT:
        return "DOUBLE_DIRECT";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TRIPLE_PARTIAL:
        return "TRIPLE_PARTIAL";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_TE_SYNC:
        return "TE_SYNC";
    case ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_PARTIAL:
        return "DOUBLE_PARTIAL";
    default:
        return "UNKNOWN";
    }
}

inline void copy_rgb565_bswap16(uint8_t *dst, const uint8_t *src, size_t bytes)
{
    if ((reinterpret_cast<uintptr_t>(dst) & 3u) == 0 && (reinterpret_cast<uintptr_t>(src) & 3u) == 0) {
        auto *d32 = reinterpret_cast<uint32_t *>(dst);
        const auto *s32 = reinterpret_cast<const uint32_t *>(src);
        size_t words = bytes >> 2;
        while (words >= 4) {
            const uint32_t w0 = s32[0];
            const uint32_t w1 = s32[1];
            const uint32_t w2 = s32[2];
            const uint32_t w3 = s32[3];
            d32[0] = ((w0 & 0x00FF00FFu) << 8) | ((w0 >> 8) & 0x00FF00FFu);
            d32[1] = ((w1 & 0x00FF00FFu) << 8) | ((w1 >> 8) & 0x00FF00FFu);
            d32[2] = ((w2 & 0x00FF00FFu) << 8) | ((w2 >> 8) & 0x00FF00FFu);
            d32[3] = ((w3 & 0x00FF00FFu) << 8) | ((w3 >> 8) & 0x00FF00FFu);
            s32 += 4;
            d32 += 4;
            words -= 4;
        }
        while (words--) {
            const uint32_t w = *s32++;
            *d32++ = ((w & 0x00FF00FFu) << 8) | ((w >> 8) & 0x00FF00FFu);
        }
        if (bytes & 2u) {
            uint16_t px = 0;
            std::memcpy(&px, s32, 2);
            px = __builtin_bswap16(px);
            std::memcpy(d32, &px, 2);
        }
        return;
    }
    size_t count = bytes >> 1;
    while (count--) {
        uint16_t px = 0;
        std::memcpy(&px, src, 2);
        px = __builtin_bswap16(px);
        std::memcpy(dst, &px, 2);
        src += 2;
        dst += 2;
    }
}

inline void copy_rows_to_stage(uint8_t *dst, const uint8_t *src, size_t row_bytes,
                               size_t src_stride, int rows, bool bswap16)
{
    if (src_stride <= row_bytes) {
        const size_t total = static_cast<size_t>(rows) * row_bytes;
        if (bswap16) {
            copy_rgb565_bswap16(dst, src, total);
        } else {
            std::memcpy(dst, src, total);
        }
        return;
    }
    for (int r = 0; r < rows; ++r) {
        if (bswap16) {
            copy_rgb565_bswap16(dst, src, row_bytes);
        } else {
            std::memcpy(dst, src, row_bytes);
        }
        dst += row_bytes;
        src += src_stride;
    }
}

} // namespace

class DisplaySourceImpl {
public:
    bool start(const DisplaySourceConfig &config);
    void stop_timers() {}
    void release_display_service();
    void stop();

    bool is_started() const
    {
        return started_;
    }

    lv_display_t *display() const
    {
        return display_;
    }

    lv_indev_t *input() const
    {
        return pointer_inputs_.primary_input();
    }

    std::string output_name() const
    {
        return output_name_;
    }

    uint32_t source_id() const
    {
        return source_id_;
    }

    uint32_t width() const
    {
        return output_width_;
    }

    uint32_t height() const
    {
        return output_height_;
    }

    // v1.8 section 3.2 counters. Compiled out unless the perf probe is enabled, so a
    // shipped product carries neither the state nor the per-frame increments; the
    // accessors stay declared and report zero.
    uint64_t frame_count() const
    {
#if BROOKESIA_GUI_LVGL_PERF_PROBE
        return frame_count_.load(std::memory_order_relaxed);
#else
        return 0;
#endif
    }

    uint64_t dropped_frame_count() const
    {
#if BROOKESIA_GUI_LVGL_PERF_PROBE
        return dropped_frame_count_.load(std::memory_order_relaxed);
#else
        return 0;
#endif
    }

    uint64_t flush_count() const
    {
#if BROOKESIA_GUI_LVGL_PERF_PROBE
        return flush_count_.load(std::memory_order_relaxed);
#else
        return 0;
#endif
    }

#if BROOKESIA_GUI_LVGL_PERF_PROBE
    // Frames completed, i.e. LVGL flush callbacks accepted by submit_frame. Not the
    // panel's physical refresh rate: with a static UI LVGL stops redrawing entirely, so
    // this counts work actually done and is the numerator the v1.8 FPS metric needs.
    std::atomic<uint64_t> frame_count_{0};
    // Partial-buffer writes the tearing path performs per refresh cycle. Kept beside
    // frame_count_ because frame_time and flush_apply analysis needs the write count.
    std::atomic<uint64_t> flush_count_{0};
    // Frames the display service refused because this source was not active. Kept apart
    // from frame_count_ so a zero rate can be told apart from a fully dropped one.
    std::atomic<uint64_t> dropped_frame_count_{0};
#endif
private:
    bool acquire_hal_interfaces();
    bool bind_display_service();
    bool select_output(std::string_view preferred_output_name);
    bool register_display_source(const DisplaySourceConfig &config);
    bool start_lvgl_adapter(const DisplaySourceConfig &config);
    bool register_panel_event_bridge();
    bool unregister_panel_event_bridge();
    esp_err_t submit_frame(int x_start, int y_start, int x_end, int y_end, const void *data, uint32_t timeout_ms);

    static bool panel_event_callback(uint8_t event, bool in_isr, void *user_ctx);
    static esp_err_t draw_bitmap_callback(
        lv_display_t *disp, esp_lcd_panel_handle_t panel, int x_start, int y_start, int x_end, int y_end,
        const void *color_map, void *user_ctx
    );
    static void spi_pipeline_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map);
    esp_err_t flush_spi_bitmap(
        lv_display_t *disp, int x_start, int y_start, int x_end, int y_end,
        const uint8_t *src, size_t src_stride, bool bswap16
    );
    // The LVGL thread owns pending_, and may publish exactly one borrowed
    // buffer. The other buffer is rendered while HAL drains each internal strip.
    struct Transfer {
        int x1, y1, x2, y2;
        const uint8_t *pixels;
        size_t src_stride;
        uint32_t epoch;
        bool bswap16;
    } transfer_{};
    std::atomic<uint32_t> source_epoch_{0};
    TaskHandle_t sender_ = nullptr;
    SemaphoreHandle_t ready_ = nullptr;
    SemaphoreHandle_t done_ = nullptr;
    SemaphoreHandle_t strip_done_ = nullptr;
    std::atomic<uint32_t> sender_inflight_{0};
    bool fused_swap_flush_ = false;
    bool pending_ = false;
    void start_sender();
    void wait_sender();
    void stop_sender();
    static void send_loop(void *context);
    DisplaySourceConfig config_{};
    std::atomic<bool> sync_first_spi_flush_{false};
    bool spi_without_panel_buffers_ = false;
    bool sync_refresh_ = false;
    bool sync_refresh_completed_ = false;
    bool sync_refresh_failed_ = false;
    friend class DisplaySource;
    std::atomic<uint32_t> lvgl_async_inflight_{0};
    service::ServiceBinding display_service_binding_;
    esp_brookesia::lib_utils::connection source_state_connection_;
    hal::InterfaceHandle<hal::display::PanelIface> panel_iface_;
    hal::display::PanelIface::EventDispatcher panel_event_dispatcher_;
    uint32_t panel_event_listener_id_ = 0;
    PixelFormat pixel_format_ = PixelFormat::Max;

    bool started_ = false;
    lv_display_t *display_ = nullptr;
    MultiTouchPointerManager pointer_inputs_;
    std::string output_name_;
    uint32_t source_id_ = 0;
    uint32_t output_width_ = 0;
    uint32_t output_height_ = 0;
};

DisplaySource::DisplaySource()
    : impl_(std::make_unique<DisplaySourceImpl>())
{
}

DisplaySource::~DisplaySource() = default;

bool DisplaySource::start(const DisplaySourceConfig &config)
{
    return impl_->start(config);
}

void DisplaySource::stop_timers()
{
    impl_->stop_timers();
}

void DisplaySource::release_display_service()
{
    impl_->release_display_service();
}

void DisplaySource::stop()
{
    impl_->stop();
}

bool DisplaySource::is_started() const
{
    return impl_->is_started();
}

lv_display_t *DisplaySource::display() const
{
    return impl_->display();
}

bool DisplaySource::refresh_sync()
{
    auto *disp = display();
    if (!disp) return false;
    impl_->sync_refresh_ = impl_->spi_without_panel_buffers_;
    impl_->sync_refresh_completed_ = false;
    impl_->sync_refresh_failed_ = false;
    lv_obj_invalidate(lv_display_get_layer_top(disp));
    // A forced transfer at a page boundary must not advance animations or
    // re-enter their completion callbacks (lv_refr_now also ticks animations).
    if (auto *timer = lv_display_get_refr_timer(disp)) lv_display_refr_timer(timer);
    impl_->sync_refresh_ = false;
    return !impl_->spi_without_panel_buffers_ || (impl_->sync_refresh_completed_ && !impl_->sync_refresh_failed_);
}

lv_indev_t *DisplaySource::input() const
{
    return impl_->input();
}

std::string DisplaySource::output_name() const
{
    return impl_->output_name();
}

uint32_t DisplaySource::source_id() const
{
    return impl_->source_id();
}

uint32_t DisplaySource::width() const
{
    return impl_->width();
}

uint32_t DisplaySource::height() const
{
    return impl_->height();
}

#if BROOKESIA_GUI_LVGL_PERF_PROBE
uint64_t DisplaySource::frame_count() const
{
    return impl_->frame_count();
}

uint64_t DisplaySource::dropped_frame_count() const
{
    return impl_->dropped_frame_count();
}

uint64_t DisplaySource::flush_count() const
{
    return impl_->flush_count();
}
#endif

bool DisplaySourceImpl::start(const DisplaySourceConfig &config)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (started_) {
        return true;
    }

    config_ = config;
    BROOKESIA_CHECK_FALSE_RETURN(acquire_hal_interfaces(), false, "Failed to acquire display HAL interfaces");
    BROOKESIA_CHECK_FALSE_RETURN(bind_display_service(), false, "Failed to bind Display service");
    BROOKESIA_CHECK_FALSE_RETURN(select_output(config.output_name), false, "Failed to select Display output");
    BROOKESIA_CHECK_FALSE_RETURN(register_display_source(config), false, "Failed to register LVGL Display source");
    BROOKESIA_CHECK_FALSE_RETURN(start_lvgl_adapter(config), false, "Failed to start LVGL adapter Display source");

    started_ = true;
    return true;
}

void DisplaySourceImpl::stop()
{
    source_state_connection_.disconnect();
    if (sender_) {
        lock_thread();
        stop_sender();
        unlock_thread();
    }
    (void)unregister_panel_event_bridge();

    if (is_timer_managed_by_port()) {
        lock_thread();
        pointer_inputs_.stop();
        unlock_thread();
    } else {
        pointer_inputs_.stop();
    }
    if (display_ != nullptr) {
        (void)esp_lv_adapter_unregister_display(display_);
        display_ = nullptr;
    }
    release_display_service();
    started_ = false;
}

void DisplaySourceImpl::release_display_service()
{
    if (source_id_ != 0) {
        auto &display_service = DisplayService::get_instance();
        if (!output_name_.empty()) {
            (void)display_service.release_output(source_id_, output_name_);
        }
        (void)display_service.unregister_source(source_id_);
    }
    display_service_binding_.release();
    source_id_ = 0;
    output_name_.clear();
    output_width_ = 0;
    output_height_ = 0;
    pixel_format_ = PixelFormat::Max;
}

bool DisplaySourceImpl::acquire_hal_interfaces()
{
    auto panel_iface = hal::acquire_first_interface<hal::display::PanelIface>();
    BROOKESIA_CHECK_NULL_RETURN(panel_iface, false, "Failed to acquire display panel interface");
    panel_iface_ = std::move(panel_iface);

    return true;
}

bool DisplaySourceImpl::bind_display_service()
{
    BROOKESIA_CHECK_FALSE_RETURN(DisplayService::Helper::is_available(), false, "Display service is not available");

    display_service_binding_ = service::ServiceManager::get_instance().bind(DisplayService::Helper::get_name().data());
    BROOKESIA_CHECK_FALSE_RETURN(display_service_binding_.is_valid(), false, "Failed to bind Display service");

    return true;
}

bool DisplaySourceImpl::select_output(std::string_view preferred_output_name)
{
    auto outputs = DisplayService::get_instance().get_outputs();
    BROOKESIA_CHECK_FALSE_RETURN(!outputs.empty(), false, "No Display output is available");

    const auto panel_instance_name = panel_iface_.instance_name();
    const auto *selected_output = &outputs.front();
    if (!preferred_output_name.empty()) {
        auto selected_it = std::find_if(outputs.begin(), outputs.end(), [preferred_output_name](const auto & output) {
            return output.name == preferred_output_name;
        });
        BROOKESIA_CHECK_FALSE_RETURN(selected_it != outputs.end(), false, "Preferred Display output is not available");
        selected_output = &(*selected_it);
    } else {
        for (const auto &output : outputs) {
            if (output.panel_instance == panel_instance_name) {
                selected_output = &output;
                break;
            }
        }
    }

    output_name_ = selected_output->name;
    output_width_ = selected_output->width;
    output_height_ = selected_output->height;
    pixel_format_ = selected_output->pixel_format;
    BROOKESIA_LOGI(
        "LVGL Display source uses output %1% (%2%x%3%, panel=%4%)", output_name_,
        selected_output->width, selected_output->height, selected_output->panel_instance
    );

    return true;
}

bool DisplaySourceImpl::register_display_source(const DisplaySourceConfig &config)
{
    DisplayService::SourceInfo source = {
        .name = config.source_name,
        .role = config.source_role,
        .preferred_outputs = {output_name_},
        .priority = 0,
    };
    auto register_result = DisplayService::get_instance().register_source(std::move(source));
    BROOKESIA_CHECK_FALSE_RETURN(
        register_result.has_value(), false, "Failed to register LVGL Display source: %1%", register_result.error()
    );
    source_id_ = register_result.value();

    auto request_result = DisplayService::get_instance().request_output(source_id_, output_name_);
    BROOKESIA_CHECK_FALSE_RETURN(
        request_result.has_value(), false, "Failed to request LVGL Display output: %1%", request_result.error()
    );

    return true;
}

bool DisplaySourceImpl::start_lvgl_adapter(const DisplaySourceConfig &config)
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_lv_adapter_config_t adapter_config = ESP_LV_ADAPTER_DEFAULT_CONFIG();
#pragma GCC diagnostic pop
    adapter_config.task_priority = config.task_priority;
    adapter_config.task_core_id = config.task_core_id;
    adapter_config.task_stack_size = config.task_stack_size;
    adapter_config.tick_period_ms = config.tick_period_ms;
    adapter_config.task_min_delay_ms = config.task_min_delay_ms;
    adapter_config.task_max_delay_ms = config.task_max_delay_ms;
    adapter_config.stack_in_psram = config.stack_in_psram;
    BROOKESIA_CHECK_ESP_ERR_RETURN(esp_lv_adapter_init(&adapter_config), false, "Failed to initialize LVGL adapter");

    hal::display::PanelIface::DriverSpecific panel_specific;
    BROOKESIA_CHECK_FALSE_RETURN(
        panel_iface_->get_driver_specific(panel_specific), false, "Failed to get panel driver data"
    );
    panel_event_dispatcher_ = panel_specific.event_dispatcher;

    const auto &display_info = panel_iface_->get_info();
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_lv_adapter_display_config_t display_config = {};
    switch (panel_specific.bus_type) {
    case hal::display::PanelIface::BusType::Generic:
        display_config = ESP_LV_ADAPTER_DISPLAY_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(
                             reinterpret_cast<esp_lcd_panel_handle_t>(panel_specific.panel_handle),
                             reinterpret_cast<esp_lcd_panel_io_handle_t>(panel_specific.io_handle),
                             static_cast<uint16_t>(display_info.h_res),
                             static_cast<uint16_t>(display_info.v_res),
                             ESP_LV_ADAPTER_ROTATE_0
                         );
        break;
    case hal::display::PanelIface::BusType::MIPI:
        display_config = ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(
                             reinterpret_cast<esp_lcd_panel_handle_t>(panel_specific.panel_handle),
                             reinterpret_cast<esp_lcd_panel_io_handle_t>(panel_specific.io_handle),
                             static_cast<uint16_t>(display_info.h_res),
                             static_cast<uint16_t>(display_info.v_res),
                             ESP_LV_ADAPTER_ROTATE_0
                         );
        display_config.tear_avoid_mode = select_tear_avoid_mode(panel_specific.frame_buffer_count);
        break;
    case hal::display::PanelIface::BusType::RGB:
        display_config = ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(
                             reinterpret_cast<esp_lcd_panel_handle_t>(panel_specific.panel_handle),
                             reinterpret_cast<esp_lcd_panel_io_handle_t>(panel_specific.io_handle),
                             static_cast<uint16_t>(display_info.h_res),
                             static_cast<uint16_t>(display_info.v_res),
                             ESP_LV_ADAPTER_ROTATE_0
                         );
        display_config.tear_avoid_mode = select_tear_avoid_mode(panel_specific.frame_buffer_count);
        break;
    default:
        BROOKESIA_LOGE("Unsupported LVGL panel bus type: %1%", panel_specific.bus_type);
        return false;
    }
    display_config.profile.require_double_buffer = config.require_double_buffer;
    display_config.profile.buffer_height = config.buffer_height;
    display_config.profile.use_psram = config.use_psram;
#pragma GCC diagnostic pop
    BROOKESIA_LOGI(
        "LVGL Display source uses bus %1%, frame buffers=%2%, tear mode=%3%",
        panel_specific.bus_type, panel_specific.frame_buffer_count,
        tear_avoid_mode_to_name(display_config.tear_avoid_mode)
    );

    // Disable adapter-owned callback registration before display creation. The callback slot is owned by
    // Brookesia HAL while this display source is active, and disabling after registration is too late.
    BROOKESIA_CHECK_ESP_ERR_RETURN(
        esp_lv_adapter_set_default_display_idf_callback_registration_enabled(false),
        false, "Failed to disable default LVGL adapter IDF callback registration"
    );
    {
        lib_utils::FunctionGuard restore_display_callback_default([]() {
            (void)esp_lv_adapter_set_default_display_idf_callback_registration_enabled(true);
        });
        display_ = esp_lv_adapter_register_display(&display_config);
    }
    BROOKESIA_CHECK_NULL_RETURN(display_, false, "Failed to register LVGL display");

    // Route LVGL flushes through the service/HAL draw path so they serialize with other
    // sources (e.g. emote) under the HAL panel mutex. Without this, the adapter's default
    // flush calls esp_lcd_panel_draw_bitmap directly (no lock), and during a source handover
    // it can interleave SPI bus transactions with emote's draw_bitmap_sync -> garbled display.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_lv_adapter_draw_bitmap_callbacks_t draw_callbacks = {
        .custom_draw_bitmap = DisplaySourceImpl::draw_bitmap_callback,
    };
#pragma GCC diagnostic pop
    BROOKESIA_CHECK_ESP_ERR_RETURN(
        esp_lv_adapter_set_draw_bitmap_callbacks(display_, &draw_callbacks, this),
        false, "Failed to set LVGL draw bitmap callback"
    );
    if ((panel_specific.draw_x_align_bytes > 1) || (panel_specific.draw_y_align_bytes > 1)) {
        const uint16_t rounder_data = static_cast<uint16_t>(
                                          (panel_specific.draw_x_align_bytes << 8) | panel_specific.draw_y_align_bytes
                                      );
        auto rounder_event_cb = [](lv_event_t *event) {
            auto *area = static_cast<lv_area_t *>(lv_event_get_param(event));
            const uint16_t rounder_data = static_cast<uint16_t>(
                                              reinterpret_cast<std::uintptr_t>(lv_event_get_user_data(event))
                                          );
            const uint8_t draw_x_align_byte = static_cast<uint8_t>((rounder_data >> 8) & 0xFF) - 1;
            const uint8_t draw_y_align_byte = static_cast<uint8_t>(rounder_data & 0xFF) - 1;
            if ((area == nullptr) || (draw_x_align_byte >= 8) || (draw_y_align_byte >= 8)) {
                return;
            }
            if (draw_x_align_byte > 0) {
                const auto x1 = area->x1;
                const auto x2 = area->x2;
                area->x1 = (x1 >> draw_x_align_byte) << draw_x_align_byte;
                area->x2 = ((x2 >> draw_x_align_byte) << draw_x_align_byte) + ((1 << draw_x_align_byte) - 1);
            }
            if (draw_y_align_byte > 0) {
                const auto y1 = area->y1;
                const auto y2 = area->y2;
                area->y1 = (y1 >> draw_y_align_byte) << draw_y_align_byte;
                area->y2 = ((y2 >> draw_y_align_byte) << draw_y_align_byte) + ((1 << draw_y_align_byte) - 1);
            }
        };
        lv_display_add_event_cb(display_, rounder_event_cb, LV_EVENT_INVALIDATE_AREA,
                                reinterpret_cast<void *>(static_cast<std::uintptr_t>(rounder_data)));
    }

#if BROOKESIA_GUI_LVGL_PERF_PROBE
    // Frame accounting must hook LVGL's display events, not the custom draw callback.
    // On this panel (MIPI DSI, TRIPLE_PARTIAL) the adapter's flush path copies pixels
    // with its own blit helpers and never calls custom_draw_bitmap, so a counter placed
    // there stayed at zero while the panel kept refreshing. REFR_READY fires once per
    // completed refresh cycle -- the refresh loop rate section 3.2 defines as FPS --
    // whereas FLUSH_FINISH fires per partial buffer write on this tearing mode.
    lv_display_add_event_cb(display_, [](lv_event_t *event) {
        auto *self = static_cast<DisplaySourceImpl *>(lv_event_get_user_data(event));
        if (self != nullptr) {
            self->frame_count_.fetch_add(1, std::memory_order_relaxed);
        }
    }, LV_EVENT_REFR_READY, this);
    lv_display_add_event_cb(display_, [](lv_event_t *event) {
        auto *self = static_cast<DisplaySourceImpl *>(lv_event_get_user_data(event));
        if (self != nullptr) {
            self->flush_count_.fetch_add(1, std::memory_order_relaxed);
        }
    }, LV_EVENT_FLUSH_FINISH, this);
#endif

    const auto input_count = MultiTouchPointerManager::resolve_input_count(output_name_);
    BROOKESIA_CHECK_FALSE_RETURN(
        pointer_inputs_.start(display_, nullptr, output_name_, input_count), false,
        "Failed to create LVGL multi-touch pointer inputs"
    );
    BROOKESIA_LOGI("LVGL Display source created %1% pointer input(s)", input_count);

    BROOKESIA_CHECK_FALSE_RETURN(register_panel_event_bridge(), false, "Failed to register LVGL panel event bridge");

    const bool spi_without_panel_buffers = panel_specific.bus_type == hal::display::PanelIface::BusType::Generic &&
                                         panel_specific.frame_buffer_count == 0;
    spi_without_panel_buffers_ = spi_without_panel_buffers;
    sync_first_spi_flush_.store(spi_without_panel_buffers);
    auto source_state_slot = [this, spi_without_panel_buffers](
                                 const std::string & source_name, const std::string & output_name,
    DisplayService::SourceState state) {
        // SPI partial buffers belong to LVGL. The service gates submissions by
        // source, so this path does not need to drain/rebind adapter buffers.
        if (source_name != config_.source_name || output_name != output_name_ || display_ == nullptr) {
            return;
        }
        if (spi_without_panel_buffers) {
            if (state == DisplayService::SourceState::Dummy) {
                source_epoch_.fetch_add(1, std::memory_order_release);
                sync_first_spi_flush_.store(true, std::memory_order_release);
                // Drain any in-flight ping-pong SPI DMA strip before Emote is granted the panel.
                const int64_t deadline = esp_timer_get_time() + 50000LL;
                while (sender_inflight_.load(std::memory_order_acquire) > 0 &&
                       esp_timer_get_time() < deadline) {
                    vTaskDelay(1);
                }
            }
            return;
        }
        if ((state != DisplayService::SourceState::Granted) &&
                (state != DisplayService::SourceState::Dummy)) {
            return;
        }

        const bool want_dummy = (state == DisplayService::SourceState::Dummy);
        if (esp_lv_adapter_get_dummy_draw_enabled(display_) != want_dummy) {
            auto dummy_draw_ret = esp_lv_adapter_set_dummy_draw(display_, want_dummy);
            if (dummy_draw_ret != ESP_OK) {
                BROOKESIA_LOGE("Failed to set LVGL dummy draw(%1%): %2%", want_dummy, esp_err_to_name(dummy_draw_ret));
            }
        }

        // if (state == DisplayService::SourceState::Granted) {
        //     auto refresh_ret = esp_lv_adapter_refresh_now(display_);
        //     if (refresh_ret != ESP_OK) {
        //         BROOKESIA_LOGW("Failed to refresh LVGL display source after state change: %1%", esp_err_to_name(refresh_ret));
        //     }
        // }
    };
    source_state_connection_ = DisplayService::get_instance().connect_source_state_changed(source_state_slot);
    BROOKESIA_CHECK_FALSE_RETURN(
        source_state_connection_.connected(), false,
        "Failed to subscribe Display SourceStateChanged for LVGL source"
    );

    if (spi_without_panel_buffers && config.spi_staging && config.spi_staging_bytes &&
        config.spi_transfer_core >= 0 && config.require_double_buffer && lv_display_is_double_buffered(display_) &&
        !lv_display_get_driver_data(display_) && pixel_format_ == PixelFormat::RGB565) {
        start_sender();
    }
    if (esp_lv_adapter_start() != ESP_OK) {
        stop_sender();
        BROOKESIA_LOGE("Failed to start LVGL adapter");
        return false;
    }

    return true;
}

bool DisplaySourceImpl::register_panel_event_bridge()
{
    if (!panel_event_dispatcher_.is_valid() || (panel_event_listener_id_ != 0)) {
        return true;
    }

    return panel_event_dispatcher_.add_listener(
               panel_event_dispatcher_.ctx, DisplaySourceImpl::panel_event_callback, this, &panel_event_listener_id_
           );
}

bool DisplaySourceImpl::unregister_panel_event_bridge()
{
    if (!panel_event_dispatcher_.is_valid() || (panel_event_listener_id_ == 0)) {
        return true;
    }

    auto result = panel_event_dispatcher_.remove_listener(panel_event_dispatcher_.ctx, panel_event_listener_id_);
    if (result) {
        panel_event_listener_id_ = 0;
    }
    return result;
}

esp_err_t DisplaySourceImpl::submit_frame(
    int x_start, int y_start, int x_end, int y_end, const void *data, uint32_t timeout_ms
)
{
    BROOKESIA_CHECK_NULL_RETURN(data, ESP_ERR_INVALID_ARG, "LVGL frame data is null");
    BROOKESIA_CHECK_FALSE_RETURN(source_id_ != 0, ESP_ERR_INVALID_STATE, "LVGL Display source is not registered");
    BROOKESIA_CHECK_FALSE_RETURN(!output_name_.empty(), ESP_ERR_INVALID_STATE, "LVGL Display output is not selected");
    BROOKESIA_CHECK_FALSE_RETURN((x_end > x_start) && (y_end > y_start), ESP_ERR_INVALID_ARG, "Invalid LVGL frame area");

    const size_t bpp = bytes_per_pixel(pixel_format_);
    BROOKESIA_CHECK_FALSE_RETURN(bpp > 0, ESP_ERR_NOT_SUPPORTED, "Unsupported Display pixel format");

    const uint32_t width = static_cast<uint32_t>(x_end - x_start);
    const uint32_t height = static_cast<uint32_t>(y_end - y_start);
    DisplayService::FrameInfo frame = {
        .x = static_cast<uint32_t>(x_start),
        .y = static_cast<uint32_t>(y_start),
        .width = width,
        .height = height,
        .pixel_format = pixel_format_,
    };

    auto present_result = DisplayService::get_instance().present_frame_sync(
                              source_id_, output_name_, frame,
                              service::RawBuffer(data, static_cast<size_t>(width) * height * bpp),
                              timeout_ms
                          );

    switch (present_result) {
    case DisplayService::PresentResult::Presented:
        return ESP_OK;
    case DisplayService::PresentResult::DroppedNotActive:
        return ESP_ERR_NOT_ALLOWED;
    case DisplayService::PresentResult::DroppedInvalidFrame:
    case DisplayService::PresentResult::Error:
    default:
        BROOKESIA_LOGW("LVGL Display frame was not presented: %1%", BROOKESIA_DESCRIBE_ENUM_TO_STR(present_result));
        return ESP_ERR_INVALID_STATE;
    }
}

bool DisplaySourceImpl::panel_event_callback(uint8_t event, bool in_isr, void *user_ctx)
{
    (void)in_isr;

    auto *self = static_cast<DisplaySourceImpl *>(user_ctx);
    if ((self == nullptr) || (self->display_ == nullptr)) {
        return false;
    }

    auto event_type = static_cast<hal::display::PanelIface::EventType>(event);
    switch (event_type) {
    case hal::display::PanelIface::EventType::ColorTransDone: {
        uint32_t sender_cur = self->sender_inflight_.load(std::memory_order_acquire);
        while (sender_cur > 0) {
            if (self->sender_inflight_.compare_exchange_weak(
                    sender_cur, sender_cur - 1, std::memory_order_acq_rel)) {
                BaseType_t wake = pdFALSE;
                if (self->strip_done_) {
                    xSemaphoreGiveFromISR(self->strip_done_, &wake);
                }
                return wake == pdTRUE;
            }
        }
        uint32_t cur = self->lvgl_async_inflight_.load(std::memory_order_acquire);
        while (cur > 0) {
            if (self->lvgl_async_inflight_.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
                return esp_lv_adapter_display_notify_color_trans_done_from_isr(self->display_);
            }
        }
        return false;
    }
    case hal::display::PanelIface::EventType::FrameDone: {
        // The HAL owns the ESP-IDF panel callback slot (adapter self-registration was disabled via
        // esp_lv_adapter_set_default_display_idf_callback_registration_enabled(false)), so the adapter
        // never sees the panel's frame-buffer-complete / refresh-done interrupt and relies on this
        // forwarding instead. The HAL maps that interrupt to FrameDone, which drives two adapter paths:
        //   - notify_frame_buf_complete: releases/rotates a pipeline buffer. Buffer-switch tear-avoid
        //     modes (TRIPLE_PARTIAL / DOUBLE_DIRECT) and dummy-draw need this, otherwise the flush path
        //     blocks forever waiting for a free buffer.
        //   - notify_frame_done: signals vsync / dummy-draw frame-done handling.
        // Both must run; OR their yield hints so a higher-priority task is resumed if either requests it.
        const bool release_yield = esp_lv_adapter_display_notify_frame_buf_complete_from_isr(self->display_);
        const bool frame_yield = esp_lv_adapter_display_notify_frame_done_from_isr(self->display_);
        return release_yield || frame_yield;
    }
    default:
        return false;
    }
}

void DisplaySourceImpl::start_sender()
{
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    ready_ = xSemaphoreCreateBinary();
    done_ = xSemaphoreCreateBinary();
    strip_done_ = xSemaphoreCreateCounting(2, 0);
    // The sender blocks on every DMA completion. Its short copies must
    // run between decoder bursts, below Wi-Fi, TCP/IP, Bluedroid and audio output.
    // Never fall back to an internal stack when external memory is tight.
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
    constexpr int priority = 15;
#else
    constexpr int priority = 6;
#endif
    if (ready_ && done_ && strip_done_ && xTaskCreatePinnedToCoreWithCaps(
            send_loop, "lcd_strip", 5120, this, priority, &sender_, config_.spi_transfer_core,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        lv_display_set_driver_data(display_, this);
        lv_display_set_flush_wait_cb(display_, [](lv_display_t *disp) {
            auto *self = static_cast<DisplaySourceImpl *>(lv_display_get_driver_data(disp));
            self->wait_sender();
        });
        if (lv_display_get_color_format(display_) == LV_COLOR_FORMAT_RGB565 &&
                lv_display_get_rotation(display_) == LV_DISPLAY_ROTATION_0) {
            lv_display_set_flush_cb(display_, DisplaySourceImpl::spi_pipeline_flush_cb);
            fused_swap_flush_ = true;
        }
        ESP_LOGI("GuiLvgl", "SPI pipeline enabled, %lu internal DMA bytes (ping-pong fused-bswap=%d), worker core %d prio=%d",
                 static_cast<unsigned long>(config_.spi_staging_bytes), fused_swap_flush_ ? 1 : 0,
                 config_.spi_transfer_core, priority);
        return;
    }
    sender_ = nullptr;
    stop_sender();
    ESP_LOGW("GuiLvgl", "No SPI worker resources, using inline transfers");
#endif
}

void DisplaySourceImpl::wait_sender()
{
    if (!pending_) return;
    // The HAL bounds each transfer and drains even on timeout. A time-based
    // early release here would let LVGL paint over pixels still being copied.
    xSemaphoreTake(done_, portMAX_DELAY);
    pending_ = false;
}

void DisplaySourceImpl::stop_sender()
{
    if (sender_) {
        wait_sender();
        if (fused_swap_flush_ && display_) {
            lv_display_set_flush_cb(display_, nullptr);
            fused_swap_flush_ = false;
        }
        lv_display_set_flush_wait_cb(display_, nullptr);
        lv_display_set_driver_data(display_, nullptr);
        lv_display_flush_ready(display_);
        transfer_.pixels = nullptr;
        xSemaphoreGive(ready_);
        xSemaphoreTake(done_, portMAX_DELAY);
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
        vTaskDeleteWithCaps(sender_);
#endif
        sender_ = nullptr;
    }
    if (ready_) vSemaphoreDelete(ready_);
    if (done_) vSemaphoreDelete(done_);
    if (strip_done_) vSemaphoreDelete(strip_done_);
    ready_ = done_ = strip_done_ = nullptr;
    sender_inflight_.store(0, std::memory_order_release);
}

void DisplaySourceImpl::send_loop(void *context)
{
    auto &self = *static_cast<DisplaySourceImpl *>(context);
    auto *stage = self.config_.spi_staging;
    const size_t half_bytes = (self.config_.spi_staging_bytes / 2) & ~size_t(63);
    uint8_t *const slots[2] = {stage, stage + half_bytes};
    uint32_t count = 0, total_us = 0, worst_us = 0, worst_strip_us = 0;
    int64_t last_job = 0;
    for (;;) {
        xSemaphoreTake(self.ready_, portMAX_DELAY);
        const auto job = self.transfer_;
        if (!job.pixels) {
            xSemaphoreGive(self.done_);
            vTaskSuspend(nullptr);
            continue;
        }
        const size_t stride = size_t(job.x2 - job.x1) * sizeof(uint16_t);
        const bool use_pingpong = (self.strip_done_ != nullptr && half_bytes >= stride);
        const int limit = static_cast<int>((use_pingpong ? half_bytes : self.config_.spi_staging_bytes) / stride);
        const bool measure = stride * (job.y2 - job.y1) >= 90000;
        const int64_t start = measure ? esp_timer_get_time() : 0;
        int64_t previous = start;
        uint32_t longest = 0;
        int y = job.y1;
        bool failed = false;

        if (use_pingpong) {
            while (xSemaphoreTake(self.strip_done_, 0) == pdTRUE) {}
            int inflight = 0;
            int slot = 0;
            for (; y < job.y2;) {
                // A rapid round-trip through Emote can grant LVGL again while
                // the worker is still draining the old page. Discard its tail.
                if (job.epoch != self.source_epoch_.load(std::memory_order_acquire)) break;
                if (inflight == 2) {
                    if (xSemaphoreTake(self.strip_done_, pdMS_TO_TICKS(100)) != pdTRUE) {
                        failed = true;
                        break;
                    }
                    --inflight;
                    if (measure) {
                        const auto now = esp_timer_get_time();
                        longest = std::max(longest, uint32_t(now - previous));
                        previous = now;
                    }
                }
                const int rows = std::min(limit, job.y2 - y);
                copy_rows_to_stage(slots[slot], job.pixels + size_t(y - job.y1) * job.src_stride,
                                   stride, job.src_stride, rows, job.bswap16);
                self.sender_inflight_.fetch_add(1, std::memory_order_acq_rel);
                const auto ret = self.submit_frame(job.x1, y, job.x2, y + rows, slots[slot], 0);
                if (ret != ESP_OK) {
                    uint32_t cur = self.sender_inflight_.load(std::memory_order_acquire);
                    while (cur > 0 && !self.sender_inflight_.compare_exchange_weak(
                            cur, cur - 1, std::memory_order_acq_rel)) {
                    }
                    self.sync_first_spi_flush_.store(true, std::memory_order_release);
                    failed = true;
                    break;
                }
                ++inflight;
                slot ^= 1;
                y += rows;
            }
            while (inflight > 0) {
                if (xSemaphoreTake(self.strip_done_, pdMS_TO_TICKS(100)) != pdTRUE) {
                    failed = true;
                    break;
                }
                --inflight;
                if (measure) {
                    const auto now = esp_timer_get_time();
                    longest = std::max(longest, uint32_t(now - previous));
                    previous = now;
                }
            }
            if (failed) {
                self.sender_inflight_.store(0, std::memory_order_release);
                while (xSemaphoreTake(self.strip_done_, 0) == pdTRUE) {}
                self.sync_first_spi_flush_.store(true, std::memory_order_release);
            }
        } else {
            for (; y < job.y2;) {
                if (job.epoch != self.source_epoch_.load(std::memory_order_acquire)) break;
                const int rows = std::min(limit, job.y2 - y);
                copy_rows_to_stage(stage, job.pixels + size_t(y - job.y1) * job.src_stride,
                                   stride, job.src_stride, rows, job.bswap16);
                const auto ret = self.submit_frame(job.x1, y, job.x2, y + rows, stage, 100);
                if (ret != ESP_OK) {
                    self.sync_first_spi_flush_.store(true, std::memory_order_release);
                    failed = true;
                    break;
                }
                y += rows;
                if (measure) {
                    const auto now = esp_timer_get_time();
                    longest = std::max(longest, uint32_t(now - previous));
                    previous = now;
                }
            }
        }
        // Release the borrowed pixels before reporting. Only sample large
        // continuous repaints. Never log between strips of a screen.
        xSemaphoreGive(self.done_);
        if (!measure || failed || y != job.y2) continue;
        if (start - last_job > 250000) count = total_us = worst_us = worst_strip_us = 0;
        last_job = previous;
        const auto elapsed = uint32_t(previous - start);
        total_us += elapsed;
        worst_us = std::max(worst_us, elapsed);
        worst_strip_us = std::max(worst_strip_us, longest);
        if (++count == 45) {
            ESP_LOGI("UI_PERF", "spi_batch=45 avg_us=%u max_us=%u max_strip_us=%u",
                     unsigned(total_us / count), unsigned(worst_us), unsigned(worst_strip_us));
            count = total_us = worst_us = worst_strip_us = 0;
        }
    }
}

void DisplaySourceImpl::spi_pipeline_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    if (!disp || !area || !px_map) {
        if (disp) lv_display_flush_ready(disp);
        return;
    }
    auto *self = static_cast<DisplaySourceImpl *>(lv_display_get_driver_data(disp));
    if (!self || esp_lv_adapter_get_dummy_draw_enabled(disp)) {
        lv_display_flush_ready(disp);
        return;
    }
    const int x_start = area->x1;
    const int y_start = area->y1;
    const int x_end = area->x2 + 1;
    const int y_end = area->y2 + 1;
    const size_t row_bytes = static_cast<size_t>(x_end - x_start) * sizeof(uint16_t);
    const auto *buf_act = lv_display_get_buf_active(disp);
    const size_t src_stride = (buf_act && buf_act->header.stride >= row_bytes)
                            ? buf_act->header.stride : row_bytes;
    const esp_err_t ret = self->flush_spi_bitmap(
        disp, x_start, y_start, x_end, y_end, px_map, src_stride, true);
    if (ret != ESP_OK) {
        lv_display_flush_ready(disp);
    }
}

esp_err_t DisplaySourceImpl::draw_bitmap_callback(
    lv_display_t *disp, esp_lcd_panel_handle_t panel, int x_start, int y_start, int x_end, int y_end,
    const void *color_map, void *user_ctx
)
{
    (void)panel;

    auto *self = static_cast<DisplaySourceImpl *>(user_ctx);
    BROOKESIA_CHECK_NULL_RETURN(self, ESP_ERR_INVALID_ARG, "LVGL Display source callback context is null");
    const size_t row_bytes = static_cast<size_t>(x_end - x_start) * bytes_per_pixel(self->pixel_format_);
    return self->flush_spi_bitmap(
        disp, x_start, y_start, x_end, y_end, static_cast<const uint8_t *>(color_map), row_bytes, false);
}

esp_err_t DisplaySourceImpl::flush_spi_bitmap(
    lv_display_t *disp, int x_start, int y_start, int x_end, int y_end,
    const uint8_t *src, size_t src_stride, bool bswap16
)
{
    // An old source's SPI completion can arrive while LVGL is entering its
    // first flush. Wait for our own transfer before that buffer can be reused,
    // and gate ColorTransDone ISR notifications strictly to LVGL async flushes.
    constexpr uint32_t kFirstSpiFlushTimeoutMs = 100;
    const bool first = sync_first_spi_flush_.exchange(false, std::memory_order_acq_rel);
    const bool sync = first || sync_refresh_;
    esp_err_t ret = ESP_OK;
    const size_t row_bytes = static_cast<size_t>(x_end - x_start) * bytes_per_pixel(pixel_format_);
    auto *stage = config_.spi_staging;
    const int max_rows = stage && row_bytes ? static_cast<int>(config_.spi_staging_bytes / row_bytes) : y_end - y_start;
    if (!src || !row_bytes || max_rows <= 0 || y_start >= y_end || (bswap16 && !stage)) {
        ret = ESP_ERR_INVALID_ARG;
    }
    if (sender_ && ret == ESP_OK && !sync) {
        // Only the LVGL owner calls the flush/wait hooks. The worker never
        // touches widgets, LVGL locks, or LVGL's ISR completion counter.
        wait_sender();
        transfer_ = {x_start, y_start, x_end, y_end, src, src_stride,
                     source_epoch_.load(std::memory_order_acquire), bswap16};
        pending_ = true;
        xSemaphoreGive(ready_);
        if (config_.on_spi_flush) config_.on_spi_flush(false);
        return ESP_OK;
    }
    if (sender_ && ret == ESP_OK) {
        // Ensure the background strip worker is idle before touching stage synchronously.
        wait_sender();
    }
    for (int y = y_start; ret == ESP_OK && y < y_end;) {
        const int rows = std::min(max_rows, y_end - y);
        const bool async = !sync && y + rows == y_end;
        if (stage) {
            copy_rows_to_stage(stage, src, row_bytes, src_stride, rows, bswap16);
        }
        if (async) {
            lvgl_async_inflight_.fetch_add(1, std::memory_order_acq_rel);
        }
        ret = submit_frame(x_start, y, x_end, y + rows, stage ? stage : src,
                           async ? 0 : kFirstSpiFlushTimeoutMs);
        src += static_cast<size_t>(rows) * src_stride;
        y += rows;
    }
    if (sync_refresh_) {
        sync_refresh_failed_ |= ret != ESP_OK;
        sync_refresh_completed_ |= lv_display_flush_is_last(disp);
    }
    if (sync) {
        if (ret != ESP_OK) {
            sync_first_spi_flush_.store(true, std::memory_order_release);
        } else {
            lv_display_flush_ready(disp);
        }
    } else if (ret != ESP_OK) {
        uint32_t cur = lvgl_async_inflight_.load(std::memory_order_acquire);
        while (cur > 0 && !lvgl_async_inflight_.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
        }
    }
    if (ret == ESP_OK && config_.on_spi_flush) {
        config_.on_spi_flush(sync);
    }
#if BROOKESIA_GUI_LVGL_PERF_PROBE
    if (ret == ESP_ERR_NOT_ALLOWED) {
        dropped_frame_count_.fetch_add(1, std::memory_order_relaxed);
    }
#endif
    if (ret == ESP_ERR_NOT_ALLOWED) {
        BROOKESIA_LOGD("LVGL Display frame dropped because source is not active");
    }
    return ret;
}

} // namespace esp_brookesia::gui::lvgl
