/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "esp_heap_caps.h"
#include "sdkconfig.h"
#include "gfx.h"
#include "private/gfx_animation_timers.h"
#include "expression_emote.h"
#include "brookesia/expression_emote/macro_configs.h"
#if !BROOKESIA_EXPRESSION_EMOTE_ENABLE_DEBUG_LOG
#   define BROOKESIA_LOG_DISABLE_DEBUG_TRACE 1
#endif
#include "private/utils.hpp"
#include "../priv_include/emote_layout.h"
#include "brookesia/lib_utils/function_guard.hpp"
#include "brookesia/lib_utils/plugin.hpp"
#include "brookesia/expression_emote/emote.hpp"
#include "brookesia/expression_emote/packed_animation.hpp"
#include "core/gfx_timer.h"
#include "widget/gfx_img.h"
#include "widget/gfx_label.h"
#include "status_island.hpp"
#include "esp_timer.h"
#include "brookesia/service_manager/dataflow/registry.hpp"
#include "brookesia/service_manager/service/manager.hpp"

namespace esp_brookesia::expression {

using EmoteHelper = service::helper::ExpressionEmote;

constexpr std::string_view VISUAL_DATAFLOW_PROVIDER_ID_DEFAULT{};
constexpr uint32_t VISUAL_DRAW_TIMEOUT_MS_DEFAULT = 5000;

static bool get_native_source_data(const Emote::AssetSource &source, emote_data_t &native_data);
static bool get_native_message_event(const std::string &event, std::string &native_event);
static std::vector<gfx_obj_t *> get_native_objs(void *handle, Emote::GFX_ObjectType type);
static size_t get_pixel_format_bytes(service::dataflow::VisualPixelFormat pixel_format);

namespace {
struct MusicOverlay {
    static constexpr unsigned Width = 360;
    static constexpr unsigned Height = 160;
    static constexpr size_t Pixels = Width * Height;
    static constexpr int64_t LoopUs = 2222222; // Four beats at 108 BPM.
    static constexpr int64_t FadeUs = 200000;
    static constexpr uint32_t FadePeriodMs = 50;
    // Leave CPU1 time for AFE, LVGL and IDLE1 during sustained playback.
    // Phase remains wall-clock based even when a source frame is skipped.
    static constexpr uint32_t PlaybackPeriodMs = 66;

    PackedAnimation clip;
    emote_handle_t native = nullptr;
    gfx_timer_handle_t timer = nullptr;
    gfx_obj_t *image = nullptr;
    uint16_t *pixels = nullptr;
    gfx_image_dsc_t descriptor{};
    std::atomic<bool> requested{false};
    bool swap16 = false;
    int64_t phase_us = 0;
    int64_t last_tick_us = 0;
    int64_t blend_us = 0;
    unsigned displayed_frame = UINT32_MAX;
    uint8_t displayed_opa = 0;

    void clear_frame()
    {
        if (image) gfx_obj_delete(image);
        image = nullptr;
        heap_caps_free(pixels);
        pixels = nullptr;
        clip.release_workspace();
        displayed_frame = UINT32_MAX;
        blend_us = 0;
    }

    void update()
    {
        const auto now = esp_timer_get_time();
        const auto elapsed = last_tick_us ? std::clamp<int64_t>(now - last_tick_us, 0, FadeUs) : 50000;
        last_tick_us = now;
        const bool playing = requested.load();
        blend_us = std::clamp<int64_t>(blend_us + (playing ? elapsed : -elapsed), 0, FadeUs);
        if (!blend_us) {
            clear_frame();
            gfx_timer_pause(timer);
            return;
        }
        if (playing && image) phase_us = (phase_us + elapsed) % LoopUs;
        const auto frame = static_cast<unsigned>(phase_us * clip.frame_count() / LoopUs);
        const auto opa = static_cast<uint8_t>(blend_us * 255 / FadeUs);
        if (!image) {
            pixels = static_cast<uint16_t *>(heap_caps_malloc(Pixels * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (pixels) image = gfx_img_create(native->gfx_disp);
            if (!image) {
                clear_frame();
                gfx_timer_pause(timer);
                return;
            }
            descriptor.header.magic = C_ARRAY_HEADER_MAGIC;
            descriptor.header.w = Width;
            descriptor.header.h = Height;
            descriptor.header.stride = Width * sizeof(uint16_t);
            descriptor.data = reinterpret_cast<const uint8_t *>(pixels);
            gfx_obj_set_pos(image, 0, 90);
        }
        const bool new_frame = frame != displayed_frame;
        if (new_frame && !clip.decode(frame, {pixels, Pixels}, swap16)) {
            clear_frame();
            gfx_timer_pause(timer);
            return;
        }
        if (new_frame || opa != displayed_opa) {
            // At full opacity the same pixels can use the direct row-copy path.
            // Keep the trailing alpha plane allocated only for the two fades.
            const bool opaque = opa == 255;
            descriptor.header.cf = opaque ? GFX_COLOR_FORMAT_RGB565 : GFX_COLOR_FORMAT_RGB565A8;
            descriptor.data_size = Pixels * (opaque ? 2 : 3);
            if (!opaque && (displayed_frame == UINT32_MAX || opa != displayed_opa)) {
                std::memset(reinterpret_cast<uint8_t *>(pixels + Pixels), opa, Pixels);
            }
            gfx_timer_set_period(timer, opaque ? PlaybackPeriodMs : FadePeriodMs);
            gfx_img_set_src(image, &descriptor);
            displayed_frame = frame;
            displayed_opa = opa;
        }
    }
} s_music;
StatusIsland s_island;

// All fields except the published ticket and timestamp are owned by the
// recursive GFX lock. At most one newer connectivity message is retained.
struct IslandPrompts {
    gfx_timer_handle_t timer = nullptr;
    std::string current, pending;
    uint32_t serial = 0;
    bool linking = false;
    bool link_presented = false;
    bool idle_after = false;
    bool launch = false;

    void on_frame()
    {
        // Count from the first visible strip, including a prompt that
        // started behind the boot splash. Do not restart on each redraw.
        if (linking && !link_presented && timer) {
            link_presented = true;
            gfx_timer_resume(timer);
        }
        if (launch && !island::presented_ms.load())
            island::presented_ms.store(uint32_t(esp_timer_get_time() / 1000));
    }
    void clear()
    {
        if (timer) gfx_timer_pause(timer);
        current.clear();
        pending.clear();
        linking = idle_after = launch = false;
        island::launch_ticket.store(0);
    }
    uint32_t next_id()
    {
        if (!++serial) ++serial;
        return serial;
    }
} s_prompts;

struct EmoteEventMsgResult {
    esp_err_t err;
    bool inplace;
};

bool is_track_marquee_text(const char *text)
{
    return text && std::string_view(text).starts_with("正在播放：");
}

void configure_island_toast_scroll(gfx_obj_t *toast, const char *text, bool music)
{
    if (!toast) return;
    if (music && is_track_marquee_text(text)) {
        const int32_t view_w = brookesia_gfx_label_view_width(toast);
        const int32_t single_w = brookesia_gfx_measure_label_text(toast, text);
        if (view_w > 0 && single_w > view_w) {
            constexpr const char *kMarqueeGap = "      ";
            const int32_t gap_w = brookesia_gfx_measure_label_text(toast, kMarqueeGap);
            const int32_t period_px = single_w + gap_w;
            if (period_px > single_w) {
                std::string doubled;
                doubled.reserve(std::strlen(text) * 2 + std::strlen(kMarqueeGap));
                doubled.append(text);
                doubled.append(kMarqueeGap);
                doubled.append(text);
                if (gfx_label_set_text(toast, doubled.c_str()) == ESP_OK) {
                    brookesia_gfx_start_island_marquee(toast, period_px);
                    return;
                }
            }
        }
    }
    brookesia_gfx_start_island_text(toast, music);
}

EmoteEventMsgResult emote_set_event_msg_or_toast(emote_handle_t native, const char *native_event,
                                                 const char *text, bool music_inplace)
{
    if (music_inplace) {
        if (auto *toast = native->def_objects[EMOTE_DEF_OBJ_LABEL_TOAST].obj;
                toast && gfx_obj_get_visible(toast) && gfx_label_set_text(toast, text) == ESP_OK) {
            configure_island_toast_scroll(toast, text, true);
            s_island.last_text = text;
            return {ESP_OK, true};
        }
    }
    return {emote_set_event_msg(native, native_event, text), false};
}

// The 360x360 pack creates these labels during asset load. The native one-second
// timer only changes text and visibility, so layout belongs here, not in a
// per-lyric update. The caller holds the GFX lock.
void layout_island(emote_handle_t native)
{
    if (auto *clock = native->def_objects[EMOTE_DEF_OBJ_LABEL_CLOCK].obj) {
        gfx_obj_set_size(clock, 80, 30);
        gfx_obj_align(clock, GFX_ALIGN_TOP_MID, 0, StatusIsland::ClockTop);
        gfx_label_set_text_align(clock, GFX_TEXT_ALIGN_CENTER);
    }
    if (auto *toast = native->def_objects[EMOTE_DEF_OBJ_LABEL_TOAST].obj) {
        gfx_obj_set_size(toast, StatusIsland::text_width(false), 30);
        gfx_obj_align(toast, GFX_ALIGN_TOP_MID, StatusIsland::text_shift(false), StatusIsland::ActivityTop);
        gfx_label_set_text_align(toast, GFX_TEXT_ALIGN_CENTER);
        gfx_label_set_scroll_speed(toast, 34);
        gfx_label_set_scroll_step(toast, 2);
    }
    // The battery outline is 36x36 and the charge bolt is 16x16. Keep both
    // outside the centered time capsule, including a three-digit percent.
    if (auto *batt = native->def_objects[EMOTE_DEF_OBJ_LABEL_BATTERY].obj)
        gfx_obj_align(batt, GFX_ALIGN_TOP_MID, -102, 54);
    if (auto *charge = native->def_objects[EMOTE_DEF_OBJ_ICON_CHARGE].obj)
        gfx_obj_align(charge, GFX_ALIGN_TOP_MID, -74, 52);
}

uint16_t *s_emote_frozen_buf = nullptr;
uint32_t s_emote_frozen_w = 0;
uint32_t s_emote_frozen_h = 0;
std::atomic<bool> s_emote_frozen_ready{false};

void capture_emote_rect(int x_start, int y_start, int x_end, int y_end, const void *data, bool swap16)
{
    if (!s_emote_frozen_buf || !data || s_emote_frozen_w == 0 || s_emote_frozen_h == 0) {
        return;
    }
    if (x_start < 0 || y_start < 0 || x_end <= x_start || y_end <= y_start) {
        return;
    }
    const int dst_w = static_cast<int>(s_emote_frozen_w);
    const int dst_h = static_cast<int>(s_emote_frozen_h);
    if (x_end > dst_w || y_end > dst_h) {
        return;
    }
    const int rect_w = x_end - x_start;
    const uint16_t *src = static_cast<const uint16_t *>(data);
    for (int y = y_start; y < y_end; ++y) {
        uint16_t *dst = s_emote_frozen_buf + y * dst_w + x_start;
        if (swap16) {
            for (int x = 0; x < rect_w; ++x) {
                dst[x] = __builtin_bswap16(src[x]);
            }
        } else {
            std::memcpy(dst, src, static_cast<size_t>(rect_w) * sizeof(uint16_t));
        }
        src += rect_w;
    }
    s_emote_frozen_ready.store(true, std::memory_order_release);
}
} // namespace

extern "C" bool brookesia_emote_get_frozen_frame(const uint8_t **data, uint32_t *w, uint32_t *h)
{
    if (!s_emote_frozen_ready.load(std::memory_order_acquire) || !s_emote_frozen_buf ||
            s_emote_frozen_w == 0 || s_emote_frozen_h == 0) {
        return false;
    }
    if (data) {
        *data = reinterpret_cast<const uint8_t *>(s_emote_frozen_buf);
    }
    if (w) {
        *w = s_emote_frozen_w;
    }
    if (h) {
        *h = s_emote_frozen_h;
    }
    return true;
}

inline static emote_handle_t get_native_handle(void *handle)
{
    return static_cast<emote_handle_t>(handle);
}

bool Emote::set_music_clip(std::span<const uint8_t> clip)
{
    if (!native_handle_) return false;
    auto *native = get_native_handle(native_handle_);
    if (gfx_emote_lock(native->gfx_handle) != ESP_OK) return false;
    lib_utils::FunctionGuard unlock([native]() { gfx_emote_unlock(native->gfx_handle); });
    if (s_music.timer) return true;
    if (!s_music.clip.set_source(clip) || s_music.clip.width() != MusicOverlay::Width ||
            s_music.clip.height() != MusicOverlay::Height) return false;
    s_music.native = native;
    s_music.swap16 = native_swap_color_bytes_;
    s_music.timer = gfx_timer_create(native->gfx_handle,
        [](void *overlay) { static_cast<MusicOverlay *>(overlay)->update(); }, MusicOverlay::FadePeriodMs, &s_music);
    if (!s_music.timer) return false;
    gfx_timer_pause(s_music.timer);
    return true;
}

void Emote::set_music_active(bool active)
{
    if (s_music.requested.exchange(active) == active || !native_handle_) return;
    auto *native = get_native_handle(native_handle_);
    if (gfx_emote_lock(native->gfx_handle) != ESP_OK) return;
    if (s_music.timer && display_source_active_.load() && (active || s_music.image)) {
        s_music.last_tick_us = 0;
        gfx_timer_set_period(s_music.timer, MusicOverlay::FadePeriodMs);
        gfx_timer_resume(s_music.timer);
    } else if (s_music.timer && !active && s_music.image) {
        gfx_timer_pause(s_music.timer);
        s_music.clear_frame();
    }
    gfx_emote_unlock(native->gfx_handle);
}

bool Emote::native_notify_flush_finished()
{
    // BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return false;
    }

    emote_notify_flush_finished(get_native_handle(native_handle_));

    return true;
}

std::string Emote::get_component_version()
{
    return make_version(
               BROOKESIA_EXPRESSION_EMOTE_VER_MAJOR, BROOKESIA_EXPRESSION_EMOTE_VER_MINOR,
               BROOKESIA_EXPRESSION_EMOTE_VER_PATCH
           );
}

bool Emote::on_init()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGI(
        "Version: %1%.%2%.%3%", BROOKESIA_EXPRESSION_EMOTE_VER_MAJOR, BROOKESIA_EXPRESSION_EMOTE_VER_MINOR,
        BROOKESIA_EXPRESSION_EMOTE_VER_PATCH
    );

    return true;
}

bool Emote::on_start()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    const auto providers = service::ServiceManager::get_instance().get_dataflow_registry().list_providers();
    const auto visual_provider = std::find_if(providers.begin(), providers.end(), [](const auto & provider) {
        return provider.available &&
               (std::find(provider.models.begin(), provider.models.end(), service::dataflow::Model::Visual) !=
                provider.models.end());
    });
    if (visual_provider != providers.end()) {
        BROOKESIA_CHECK_FALSE_RETURN(setup_display_source(), false, "Failed to setup Emote visual source");
    }
    BROOKESIA_CHECK_FALSE_RETURN(is_configured(), false, "Emote is not configured");

    BROOKESIA_LOGD("Emote start with config: %1%", BROOKESIA_DESCRIBE_TO_STR(config_));

    // SetConfig can replace config_ after native initialization. The flush bytes
    // must be decoded using the format given to the running renderer.
    native_swap_color_bytes_ = config_.flag_swap_color_bytes;
    auto flush_cb = +[](int x_start, int y_start, int x_end, int y_end, const void *data, emote_handle_t handle) {
        // BROOKESIA_LOG_TRACE_GUARD();

        auto *self = static_cast<Emote *>(emote_get_user_data(handle));
        BROOKESIA_CHECK_NULL_EXIT(self, "Invalid user data");

        const bool auto_notify_flush_finished = self->display_operation_ && self->display_operation_->is_available();
        lib_utils::FunctionGuard notify_guard([handle, auto_notify_flush_finished]() {
            if (auto_notify_flush_finished) {
                emote_notify_flush_finished(handle);
            }
        });

        /* When Display service is available and Emote is not the active display source,
           skip JSON event serialization and display submission completely to save CPU. */
        if (auto_notify_flush_finished && !self->display_source_active_.load(std::memory_order_acquire)) {
            return;
        }

        /* Keep a live PSRAM RGB565 snapshot of the current Emote frame so LVGL high-layer
           cover transitions (ControlCenter pull-down & Launcher pull-left) reveal the exact
           frozen animation frame underneath instead of flashing black. */
        const void *raw = data;
        data = s_island.compose(x_start, y_start, x_end, y_end, data, self->native_swap_color_bytes_);
        capture_emote_rect(x_start, y_start, x_end, y_end, data, self->native_swap_color_bytes_);

        // The display service takes the pixels directly. Avoid serializing a
        // separate JSON event per strip when no external consumer is attached.
        const auto registry = self->get_event_registry();
        const auto event = BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventId::FlushReady);
        if (registry && registry->has_subscribers(event)) {
            EmoteHelper::FlushReadyEventParam param = {
                .x_start = x_start,
                .y_start = y_start,
                .x_end = x_end,
                .y_end = y_end,
                .data = data,
            };
            self->publish_event(event, service::EventItemMap{
                {"Param", BROOKESIA_DESCRIBE_TO_JSON(param).as_object()},
            });
        }

        if (auto_notify_flush_finished) {
            auto ret = self->submit_display_frame(x_start, y_start, x_end, y_end, data);
            if (ret == ESP_ERR_NOT_ALLOWED) {
                BROOKESIA_LOGD("Emote frame dropped because source is not active");
            } else {
                BROOKESIA_CHECK_ESP_ERR_EXIT(ret, "Failed to submit Emote Display frame");
                if (data != raw && x_start < 260 && x_end > 100) {
                    island::visible.store(island::frame(s_island.showing(), s_island.half));
                    if (y_start <= island::center_y && y_end > island::center_y) s_prompts.on_frame();
                }
                if (gfx_disp_is_flushing_last(handle->gfx_disp) &&
                        self->resume_animations_on_flush_.exchange(false, std::memory_order_acq_rel)) {
                    self->set_animations_paused(false);
                }
            }
        }
    };
    emote_config_t native_config = {
        .flags = {
            .swap = native_swap_color_bytes_,
            .double_buffer = config_.flag_double_buffer,
            .buff_dma = config_.flag_buff_dma,
            .buff_spiram = config_.flag_buff_spiram,
        },
        .gfx_emote = {
            .h_res = static_cast<int>(config_.h_res),
            .v_res = static_cast<int>(config_.v_res),
            .fps = static_cast<int>(config_.fps),
        },
        .buffers = {
            .buf_pixels = config_.buf_pixels,
        },
        .task = {
            .task_priority = config_.task_priority,
            .task_stack = config_.task_stack,
            .task_affinity = (config_.task_affinity >= CONFIG_SOC_CPU_CORES_NUM) ? -1 : config_.task_affinity,
            .task_stack_in_ext = config_.task_stack_in_ext,
        },
        .flush_cb = flush_cb,
        .update_cb = nullptr,
        .user_data = this,
    };
    if (config_.h_res > 0 && config_.v_res > 0) {
        const size_t pixels = static_cast<size_t>(config_.h_res) * static_cast<size_t>(config_.v_res);
        if (s_emote_frozen_buf == nullptr || s_emote_frozen_w != config_.h_res || s_emote_frozen_h != config_.v_res) {
            if (s_emote_frozen_buf != nullptr) {
                heap_caps_free(s_emote_frozen_buf);
                s_emote_frozen_buf = nullptr;
            }
            s_emote_frozen_buf = static_cast<uint16_t *>(
                heap_caps_calloc(pixels, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
            );
            s_emote_frozen_w = s_emote_frozen_buf ? config_.h_res : 0;
            s_emote_frozen_h = s_emote_frozen_buf ? config_.v_res : 0;
            s_emote_frozen_ready.store(false, std::memory_order_release);
        }
    }

    if (config_.h_res == 360 && config_.v_res == 360 && config_.buf_pixels <= 360U * 360U) {
        s_island.capacity = config_.buf_pixels;
        s_island.strip = static_cast<uint16_t *>(heap_caps_malloc(
            s_island.capacity * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    native_handle_ = emote_init(&native_config);
    if (!native_handle_) {
        heap_caps_free(s_island.strip);
        s_island = {};
    }
    BROOKESIA_CHECK_NULL_RETURN(native_handle_, false, "Failed to initialize native emote");

    if (display_operation_ && !display_output_name_.empty()) {
        auto active_source_result = display_operation_->get_active_source(display_output_name_);
        const bool is_active = active_source_result.has_value() &&
                               (active_source_result.value() == DISPLAY_SOURCE_NAME);
        display_source_active_.store(is_active, std::memory_order_release);
        if (is_active) {
            (void)refresh_native();
        } else {
            set_animations_paused(true);
        }
    } else {
        display_source_active_.store(true, std::memory_order_release);
    }

    return true;
}

void Emote::on_stop()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    clear_display_source();

    if (native_handle_) {
        if (auto cb = before_assets_release_cb_.load(std::memory_order_acquire)) {
            cb();
        }
        auto *native = get_native_handle(native_handle_);
        if (s_music.timer && gfx_emote_lock(native->gfx_handle) == ESP_OK) {
            gfx_timer_delete(native->gfx_handle, s_music.timer);
            s_music.timer = nullptr;
            s_music.clear_frame();
            s_music.requested.store(false);
            gfx_emote_unlock(native->gfx_handle);
        }
        if (gfx_emote_lock(native->gfx_handle) == ESP_OK) {
            s_prompts.clear();
            if (s_prompts.timer) gfx_timer_delete(native->gfx_handle, s_prompts.timer);
            s_prompts.timer = nullptr;
            if (s_island.timer) gfx_timer_delete(native->gfx_handle, s_island.timer);
            s_island.timer = nullptr;
            gfx_emote_unlock(native->gfx_handle);
        }
        auto result = emote_deinit(get_native_handle(native_handle_));
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(result, {}, {
            BROOKESIA_LOGE("Failed to deinitialize native emote");
        });
        native_handle_ = nullptr;
        island::visible.store(0);
        heap_caps_free(s_island.strip);
        s_island = {};
    }

    return;
}

std::expected<void, std::string> Emote::function_set_config(const boost::json::object &config)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    auto result = BROOKESIA_DESCRIBE_FROM_JSON(config, config_);
    if (!result) {
        return std::unexpected("Invalid config: " + BROOKESIA_DESCRIBE_TO_STR(config));
    }

    is_configured_ = true;

    return {};
}

std::expected<void, std::string> Emote::function_load_assets_source(const boost::json::object &source)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    BROOKESIA_LOGD("Params: source(%1%)", BROOKESIA_DESCRIBE_TO_STR(source));

    AssetSource source_data;
    emote_data_t native_data;
    auto result = BROOKESIA_DESCRIBE_FROM_JSON(source, source_data);
    if (!result || !get_native_source_data(source_data, native_data)) {
        return std::unexpected("Invalid source: " + BROOKESIA_DESCRIBE_TO_STR(source));
    }

    auto *native = get_native_handle(native_handle_);
    if (auto cb = before_assets_release_cb_.load(std::memory_order_acquire)) {
        cb();
    }
    auto load_result = emote_mount_and_load_assets(native, &native_data);
    if (load_result != ESP_OK) {
        return std::unexpected(
                   "Failed to load assets from source: " + BROOKESIA_DESCRIBE_TO_STR(source) + ", error: " +
                   std::string(esp_err_to_name(load_result))
               );
    }
    if (s_island.strip && gfx_emote_lock(native->gfx_handle) == ESP_OK) {
        layout_island(native);
        gfx_emote_unlock(native->gfx_handle);
    }
    return {};
}

std::expected<void, std::string> Emote::function_set_emoji(const std::string &emoji)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    BROOKESIA_LOGD("Params: emoji(%1%)", emoji);

    auto set_result = emote_set_anim_emoji(get_native_handle(native_handle_), emoji.c_str());
    if (set_result != ESP_OK) {
        return std::unexpected(
                   "Failed to set emoji: " + BROOKESIA_DESCRIBE_TO_STR(emoji) + ", error: " +
                   std::string(esp_err_to_name(set_result))
               );
    }

    if (!set_obj_visible(GFX_ObjectType::Emoji, true)) {
        return std::unexpected("Failed to show emoji: " + BROOKESIA_DESCRIBE_TO_STR(emoji));
    }
    boot_face_.store(emoji == "sleepy" ? BootFace::Sleepy :
                     emoji == "idle" ? BootFace::Idle : BootFace::Neutral);
    if (display_operation_ && !display_source_active_.load(std::memory_order_acquire)) {
        set_animations_paused(true);
    }

    return {};
}

std::expected<void, std::string> Emote::function_hide_emoji()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    auto hide_result = set_obj_visible(GFX_ObjectType::Emoji, false);
    if (!hide_result) {
        return std::unexpected("Failed to hide emoji");
    }

    return {};
}

std::expected<void, std::string> Emote::function_refresh_all()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    BROOKESIA_LOGD("Refresh all the screen");

    auto refresh_result = emote_notify_all_refresh(get_native_handle(native_handle_));
    if (refresh_result != ESP_OK) {
        return std::unexpected(
                   "Failed to refresh all, error: " + std::string(esp_err_to_name(refresh_result))
               );
    }

    return {};
}

void Emote::set_before_assets_release_callback(void (*cb)())
{
    before_assets_release_cb_.store(cb, std::memory_order_release);
}

const void *Emote::text_font() const
{
    if (!is_running() || !native_handle_) {
        return nullptr;
    }
    auto *native = get_native_handle(native_handle_);
    return native ? static_cast<const void *>(native->gfx_font) : nullptr;
}

bool Emote::setup_display_source()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    service::dataflow::VisualOperationConfig operation_config;
    operation_config.owner = get_attributes().name;
    operation_config.provider_id = std::string(VISUAL_DATAFLOW_PROVIDER_ID_DEFAULT);
    operation_config.model = service::dataflow::Model::Visual;
    operation_config.source = {
        .name = std::string(DISPLAY_SOURCE_NAME),
        .role = std::string(DISPLAY_SOURCE_ROLE),
        .preferred_outputs = {},
        .priority = 0,
    };
    auto operation_result = service::ServiceManager::get_instance().get_dataflow_registry().open_visual_operation(
                                std::move(operation_config)
                            );
    BROOKESIA_CHECK_FALSE_RETURN(
        operation_result.has_value(), false, "Failed to open Emote visual data-flow operation: %1%", operation_result.error()
    );
    auto display_operation = std::move(operation_result.value());
    auto operation_cleanup_guard = lib_utils::FunctionGuard([&display_operation]() {
        if (display_operation) {
            display_operation->close();
        }
    });

    auto outputs = display_operation->get_outputs();
    BROOKESIA_CHECK_FALSE_RETURN(!outputs.empty(), false, "No visual data-flow output is available");

    const auto &output = outputs.front();
    display_output_name_ = output.output.name;
    display_pixel_format_ = output.pixel_format;

    const bool swap_color_bytes = output.byte_order == service::dataflow::VisualByteOrder::Swap16;

    if (!is_configured_) {
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT && CONFIG_SPIRAM
        // Binding starts the native renderer before the app's SetConfig call.
        constexpr bool use_psram = true;
#else
        constexpr bool use_psram = false;
#endif
        config_ = Config{
            .h_res = output.output.width,
            .v_res = output.output.height,
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT && CONFIG_SPIRAM
            /* 90-line PSRAM strip (64.8 KiB <= spi max_transfer_sz 129.6 KiB): 4 zero-split
               QSPI DMA transfers/frame instead of 23, paired with 24 FPS matching 20 FPS assets. */
            .buf_pixels = static_cast<size_t>(output.output.width * 90),
            .fps = 24,
            .task_priority = 8,
#else
            .buf_pixels = static_cast<size_t>(output.output.width * 16),
            .fps = 30,
            .task_priority = 5,
#endif
            .task_stack = 8 * 1024,
            .task_affinity = 1,
            .task_stack_in_ext = use_psram,
            .flag_swap_color_bytes = swap_color_bytes,
            .flag_double_buffer = false,
            .flag_buff_dma = true,
            .flag_buff_spiram = use_psram,
        };
        is_configured_ = true;
    } else {
        if (config_.h_res == 0) {
            config_.h_res = output.output.width;
        }
        if (config_.v_res == 0) {
            config_.v_res = output.output.height;
        }
        if (config_.buf_pixels == 0) {
            config_.buf_pixels = static_cast<size_t>(config_.h_res * 16);
        }
        if (config_.fps == 0) {
            config_.fps = 30;
        }
        if (config_.task_priority == 0) {
            config_.task_priority = 5;
        }
        if (config_.task_stack == 0) {
            config_.task_stack = 8 * 1024;
        }
    }

    auto request_result = display_operation->request_output(display_output_name_);
    BROOKESIA_CHECK_FALSE_RETURN(
        request_result.has_value(), false, "Failed to request Emote visual data-flow output: %1%", request_result.error()
    );

    display_source_state_connection_ = display_operation->connect_source_state_changed(
    [this](const std::string & source_name, const std::string & output_name, service::dataflow::SourceState state) {
        if ((source_name != DISPLAY_SOURCE_NAME) || (output_name != display_output_name_)) {
            return;
        }
        const bool is_active = (state == service::dataflow::SourceState::Granted);
        // Present the held frame before the native animation can advance again.
        resume_animations_on_flush_.store(is_active, std::memory_order_release);
        display_source_active_.store(is_active, std::memory_order_release);
        if (is_active) {
            (void)refresh_native();
        } else {
            set_animations_paused(true);
        }
    }
                                       );
    BROOKESIA_CHECK_FALSE_RETURN(
        display_source_state_connection_.connected(), false,
        "Failed to subscribe visual data-flow SourceStateChanged for Emote source"
    );

    display_operation_ = std::move(display_operation);
    operation_cleanup_guard.release();

    return true;
}

void Emote::clear_display_source()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    display_source_state_connection_.disconnect();
    resume_animations_on_flush_.store(false, std::memory_order_release);

    if (display_operation_) {
        display_operation_->close();
        display_operation_.reset();
    }

    display_output_name_.clear();
    display_pixel_format_ = service::dataflow::VisualPixelFormat::Unknown;
}

esp_err_t Emote::submit_display_frame(int x_start, int y_start, int x_end, int y_end, const void *data)
{
    BROOKESIA_CHECK_NULL_RETURN(data, ESP_ERR_INVALID_ARG, "Emote frame data is null");
    BROOKESIA_CHECK_FALSE_RETURN(
        display_operation_ && display_operation_->is_available(), ESP_ERR_INVALID_STATE,
        "Emote visual data-flow operation is not available"
    );
    BROOKESIA_CHECK_FALSE_RETURN(
        !display_output_name_.empty(), ESP_ERR_INVALID_STATE, "Emote visual data-flow output is not selected"
    );
    BROOKESIA_CHECK_FALSE_RETURN((x_end > x_start) && (y_end > y_start), ESP_ERR_INVALID_ARG, "Invalid Emote frame area");

    const size_t bpp = get_pixel_format_bytes(display_pixel_format_);
    BROOKESIA_CHECK_FALSE_RETURN(bpp > 0, ESP_ERR_NOT_SUPPORTED, "Unsupported visual output pixel format");

    const uint32_t width = static_cast<uint32_t>(x_end - x_start);
    const uint32_t height = static_cast<uint32_t>(y_end - y_start);
    service::dataflow::VisualFrameInfo frame = {
        .x = static_cast<uint32_t>(x_start),
        .y = static_cast<uint32_t>(y_start),
        .width = width,
        .height = height,
        .pixel_format = display_pixel_format_,
    };

    auto present_result = display_operation_->present_frame_sync(
                              display_output_name_, frame,
                              std::span<const uint8_t>(
                                  static_cast<const uint8_t *>(data), static_cast<size_t>(width) * height * bpp
                              ),
                              VISUAL_DRAW_TIMEOUT_MS_DEFAULT
                          );

    switch (present_result) {
    case service::dataflow::VisualPresentResult::Presented:
        return ESP_OK;
    case service::dataflow::VisualPresentResult::DroppedNotActive:
        return ESP_ERR_NOT_ALLOWED;
    case service::dataflow::VisualPresentResult::DroppedInvalidFrame:
    case service::dataflow::VisualPresentResult::DroppedQueueFull:
    case service::dataflow::VisualPresentResult::Error:
    default:
        BROOKESIA_LOGW("Emote visual frame was not presented: %1%", BROOKESIA_DESCRIBE_ENUM_TO_STR(present_result));
        return ESP_ERR_INVALID_STATE;
    }
}

bool Emote::refresh_native()
{
    if (native_handle_ == nullptr) {
        return false;
    }

    auto refresh_result = emote_notify_all_refresh(get_native_handle(native_handle_));
    if (refresh_result != ESP_OK) {
        BROOKESIA_LOGE("Failed to refresh Emote after active source switch: %1%", esp_err_to_name(refresh_result));
        return false;
    }
    return true;
}

void Emote::set_animations_paused(bool paused)
{
    if (native_handle_ == nullptr) {
        return;
    }
    auto *native = get_native_handle(native_handle_);
    if (native->gfx_handle == nullptr) {
        return;
    }

    if (gfx_emote_lock(native->gfx_handle) != ESP_OK) {
        return;
    }
    lib_utils::FunctionGuard unlock_guard([&]() {
        gfx_emote_unlock(native->gfx_handle);
    });

    const gfx_obj_t *animations[] = {
        native->def_objects[EMOTE_DEF_OBJ_ANIM_EYE].obj,
        native->def_objects[EMOTE_DEF_OBJ_ANIM_LISTEN].obj,
        native->def_objects[EMOTE_DEF_OBJ_ANIM_EMERG_DLG].obj,
    };
    brookesia_gfx_set_animation_timers_paused(native->gfx_handle, animations, std::size(animations), paused);
    if (s_music.timer) {
        if (paused) {
            gfx_timer_pause(s_music.timer);
        } else if (s_music.requested.load() || s_music.image) {
            s_music.last_tick_us = 0;
            gfx_timer_resume(s_music.timer);
        }
    }
}

std::expected<void, std::string> Emote::function_set_animation(const std::string &animation)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    BROOKESIA_LOGD("Params: animation(%1%)", animation);

    auto set_result = emote_set_dialog_anim(get_native_handle(native_handle_), animation.c_str());
    if (set_result != ESP_OK) {
        return std::unexpected(
                   "Failed to set animation: " + BROOKESIA_DESCRIBE_TO_STR(animation) + ", error: " +
                   std::string(esp_err_to_name(set_result))
               );
    }

    if (!set_obj_visible(GFX_ObjectType::Animation, true)) {
        return std::unexpected("Failed to show animation: " + BROOKESIA_DESCRIBE_TO_STR(animation));
    }
    if (display_operation_ && !display_source_active_.load(std::memory_order_acquire)) {
        set_animations_paused(true);
    }

    return {};
}

std::expected<void, std::string> Emote::function_insert_animation(const std::string &animation, double duration_ms)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    BROOKESIA_LOGD("Params: animation(%1%), duration_ms(%2%)", animation, duration_ms);

    auto insert_result = emote_insert_anim_dialog(
                             get_native_handle(native_handle_), animation.c_str(), static_cast<uint32_t>(duration_ms)
                         );
    if (insert_result != ESP_OK) {
        // The native insert hides the eyes before looking up the requested clip.
        emote_stop_anim_dialog(get_native_handle(native_handle_));
        return std::unexpected(
                   "Failed to insert animation: " + BROOKESIA_DESCRIBE_TO_STR(animation) + ", error: " +
                   std::string(esp_err_to_name(insert_result))
               );
    }

    if (!set_obj_visible(GFX_ObjectType::Animation, true)) {
        emote_stop_anim_dialog(get_native_handle(native_handle_));
        return std::unexpected("Failed to show animation: " + BROOKESIA_DESCRIBE_TO_STR(animation));
    }
    if (display_operation_ && !display_source_active_.load(std::memory_order_acquire)) {
        set_animations_paused(true);
    }

    return {};
}

std::expected<void, std::string> Emote::function_stop_animation()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    auto stop_result = emote_stop_anim_dialog(get_native_handle(native_handle_));
    if (stop_result != ESP_OK) {
        return std::unexpected(
                   "Failed to stop animation, error: " + std::string(esp_err_to_name(stop_result))
               );
    }

    return {};
}

std::expected<void, std::string> Emote::function_wait_animation_frame_done(double timeout_ms)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    BROOKESIA_LOGD("Params: timeout_ms(%1%)", timeout_ms);

    auto wait_result = emote_wait_emerg_dlg_done(get_native_handle(native_handle_), static_cast<uint32_t>(timeout_ms));
    if (wait_result != ESP_OK) {
        return std::unexpected(
                   "Failed to wait animation frame done, error: " + std::string(esp_err_to_name(wait_result))
               );
    }

    return {};
}

bool Emote::offer_power_hint(std::unique_ptr<island::ChargeLabel> label)
{
    if (!is_running() || !native_handle_) return false;
    auto *native = get_native_handle(native_handle_);
    if (gfx_emote_lock(native->gfx_handle) != ESP_OK) return false;
    lib_utils::FunctionGuard unlock([native]() { gfx_emote_unlock(native->gfx_handle); });
    if (label && (!display_source_active_.load() || s_prompts.linking || s_prompts.launch)) return false;
    return s_island.power_hint(native, std::move(label));
}

uint32_t Emote::announce_app(const char *name)
{
    if (!name || !is_running() || !native_handle_) return 0;
    auto *native = get_native_handle(native_handle_);
    if (gfx_emote_lock(native->gfx_handle) != ESP_OK) return 0;
    lib_utils::FunctionGuard unlock([native]() { gfx_emote_unlock(native->gfx_handle); });
    if (!s_island.strip || !display_source_active_.load() ||
            (s_island.items.primary != island::Item::Voice && island::blocks_charge(s_island.items))) return 0;
    s_prompts.clear();
    auto result = function_set_event_msg(BROOKESIA_DESCRIBE_TO_STR(AssetMessageType::System),
                                        std::string("打开") + name + "中");
    if (!result) return 0;
    s_prompts.launch = true;
    island::presented_ms.store(0);
    const uint32_t id = s_prompts.next_id();
    island::launch_ticket.store(id);
    s_island.change(native, s_island.items, id);
    return id;
}

void Emote::dismiss_announcement(uint32_t ticket)
{
    if (!ticket || !is_running() || !native_handle_) return;
    auto *native = get_native_handle(native_handle_);
    if (gfx_emote_lock(native->gfx_handle) != ESP_OK) return;
    lib_utils::FunctionGuard unlock([native]() { gfx_emote_unlock(native->gfx_handle); });
    if (island::launch_ticket.load() != ticket) return;
    s_prompts.clear();
    (void)function_hide_event_message();
}

std::expected<void, std::string> Emote::function_set_event_msg(const std::string &event, const std::string &message)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    BROOKESIA_LOGD("Params: event(%1%), message(%2%)", event, message);

    std::string native_event;
    if (!get_native_message_event(event, native_event)) {
        return std::unexpected("Invalid event: " + BROOKESIA_DESCRIBE_TO_STR(event));
    }

    auto *native = get_native_handle(native_handle_);
    const bool music = event == BROOKESIA_DESCRIBE_TO_STR(AssetMessageType::Music);
    // GFX uses a recursive lock. Keep event, icon and scroll state atomic with
    // respect to the render task. Repeated lyric notifications must not reset offset.
    if (gfx_emote_lock(native->gfx_handle) != ESP_OK) return std::unexpected("Emote unavailable");
    lib_utils::FunctionGuard unlock([native]() { gfx_emote_unlock(native->gfx_handle); });
    // Invalidate queued music/notice messages when the voice agent takes
    // the foreground. Battery telemetry is independent of the text surface.
    if (!music && native_event != EMOTE_MGR_EVT_BAT && !message.starts_with("@link/"))
        s_island.last_sequence = island::sequence.load();
    using island::Item;
    island::Pair items{native_event == EMOTE_MGR_EVT_IDLE ? Item::Clock : Item::Voice, Item::Clock};
    uint32_t notice = 0;
    const char *text = message.c_str();
    if (music && message.size() >= 31 && message.starts_with("@island/")) {
        auto field = [text](int i, int n, uint32_t &out) {
            const auto result = std::from_chars(text + i, text + i + n, out, 16);
            return result.ec == std::errc{} && result.ptr == text + i + n && *result.ptr == '/';
        };
        uint32_t seq = 0, pair = 0;
        if (!field(8, 8, seq) || !field(17, 4, pair) || !field(22, 8, notice) ||
                (pair >> 8) > unsigned(Item::Notice) || (pair & 255) > unsigned(Item::Notice)) return {};
        if (int32_t(seq - s_island.last_sequence) <= 0) return {};
        s_island.last_sequence = seq;
        items = island::Pair::from(static_cast<uint16_t>(pair));
        text += 31;
        if (items.primary == Item::Clock) native_event = EMOTE_MGR_EVT_IDLE;
    }
    if (music && *text && s_island.items.pack() == items.pack() && notice == s_island.notice_id &&
            s_island.last_text == text) return {};
    // Dispatch timed prompts only after decoding the real foreground item.
    // A monitor, pairing or update prompt can always preempt an app launch.
    if (native_event != EMOTE_MGR_EVT_BAT) {
        const bool link = native_event == EMOTE_MGR_EVT_SYS && message.starts_with("@link/");
        const bool urgent = (items.primary != Item::Voice && island::blocks_charge(items)) ||
                            items.other == Item::Monitor;
        if (s_prompts.launch && !urgent) return {};
        if (link && s_island.strip) {
            if (s_island.charge || s_island.items.primary == Item::Music ||
                    (s_island.items.primary != Item::Voice && island::blocks_charge(s_island.items))) return {};
            text += 6;
            if (s_prompts.linking) {
                if (s_prompts.current != text && s_prompts.pending != text) s_prompts.idle_after = false;
                s_prompts.pending = s_prompts.current == text ? "" : text;
                return {};
            }
            if (s_prompts.current == text) return {};
            if (!s_prompts.timer) {
                s_prompts.timer = gfx_timer_create(native->gfx_handle, [](void *arg) {
                    auto &prompts = s_prompts;
                    gfx_timer_pause(prompts.timer);
                    if (!prompts.linking) return;
                    auto *self = static_cast<Emote *>(arg);
                    prompts.linking = false;
                    if (!prompts.pending.empty()) {
                        auto next = std::move(prompts.pending);
                        prompts.pending.clear();
                        (void)self->function_set_event_msg(BROOKESIA_DESCRIBE_TO_STR(AssetMessageType::System),
                                                           "@link/" + next);
                    } else {
                        // A disconnected or unprovisioned watch may never
                        // send Ready. Let the final prompt settle, then yield.
                        if (!prompts.idle_after && prompts.current != "小智已就绪") {
                            prompts.idle_after = true;
                            prompts.linking = true;
                            gfx_timer_resume(prompts.timer);
                            return;
                        }
                        (void)self->function_hide_event_message();
                    }
                }, island::link_hold_ms, this);
            }
            if (s_prompts.timer) {
                s_prompts.current = text;
                s_prompts.linking = true;
                s_prompts.link_presented = false;
                notice = s_prompts.next_id();
                gfx_timer_resume(s_prompts.timer);
            }
        } else {
            if (link) text += 6;
            if (s_prompts.linking && items.primary == Item::Clock) {
                s_prompts.idle_after = true;
                return {};
            }
            s_prompts.clear();
        }
    }
    auto set_result = emote_set_event_msg_or_toast(
        native, native_event.c_str(), text,
        music && *text && s_island.strip && s_island.items.pack() == items.pack() &&
        items.primary == Item::Music && notice == s_island.notice_id);
    if (set_result.inplace) return {};
    if (set_result.err == ESP_OK && native_event != EMOTE_MGR_EVT_BAT && s_island.strip) {
        const bool dual = items.other != Item::Clock;
        if (auto *toast = native->def_objects[EMOTE_DEF_OBJ_LABEL_TOAST].obj) {
            if (dual != (s_island.items.other != Item::Clock)) {
                gfx_obj_set_size(toast, StatusIsland::text_width(dual), 30);
                gfx_obj_align(toast, GFX_ALIGN_TOP_MID, StatusIsland::text_shift(dual), StatusIsland::ActivityTop);
            }
            if (items.primary != Item::Clock)
                configure_island_toast_scroll(toast, text, items.primary == Item::Music);
        }
        s_island.last_text = music ? text : "";
        s_island.change(native, items, notice);
        auto *icon = native->def_objects[EMOTE_DEF_OBJ_ICON_STATUS].obj;
        if (music && items.primary != Item::Clock && icon) gfx_obj_set_visible(icon, false);
        if (icon && gfx_obj_get_visible(icon)) {
            const bool idle = items.primary == Item::Clock;
            gfx_obj_align(icon, GFX_ALIGN_TOP_MID, idle ? -94 : -87, idle ? 46 : 49);
        }
    }
    if (set_result.err != ESP_OK) {
        return std::unexpected(
                   "Failed to set event message: " + BROOKESIA_DESCRIBE_TO_STR(event) + ", error: " +
                   std::string(esp_err_to_name(set_result.err))
               );
    }

    return {};
}

std::expected<void, std::string> Emote::function_hide_event_message()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    auto *native = get_native_handle(native_handle_);
    if (gfx_emote_lock(native->gfx_handle) != ESP_OK) return std::unexpected("Emote unavailable");
    lib_utils::FunctionGuard unlock([native]() { gfx_emote_unlock(native->gfx_handle); });
    if (s_prompts.launch) return {};
    if (s_prompts.linking) {
        s_prompts.idle_after = true;
        return {};
    }
    s_prompts.clear();
    s_island.last_sequence = island::sequence.load();
    if (s_island.strip && s_island.items.other != island::Item::Clock) layout_island(native);
    s_island.change(native, {island::Item::Clock, island::Item::Clock});
    s_island.last_text.clear();
    auto hide_result = emote_set_event_msg(native, s_island.strip ? EMOTE_MGR_EVT_IDLE : EMOTE_MGR_EVT_OFF, "");
    if (s_island.strip && hide_result == ESP_OK) {
        if (auto *icon = native->def_objects[EMOTE_DEF_OBJ_ICON_STATUS].obj)
            gfx_obj_align(icon, GFX_ALIGN_TOP_MID, -94, 46);
    }
    if (hide_result != ESP_OK) {
        return std::unexpected(
                   "Failed to hide event message, error: " + std::string(esp_err_to_name(hide_result))
               );
    }

    return {};
}

std::expected<void, std::string> Emote::function_set_qrcode(const std::string &qrcode)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    BROOKESIA_LOGD("Params: qrcode(%1%)", qrcode);

    auto set_result = emote_set_qrcode_data(get_native_handle(native_handle_), qrcode.c_str());
    if (set_result != ESP_OK) {
        return std::unexpected(
                   "Failed to set qrcode: " + BROOKESIA_DESCRIBE_TO_STR(qrcode) + ", error: " +
                   std::string(esp_err_to_name(set_result))
               );
    }

    if (!set_obj_visible(GFX_ObjectType::Qrcode, true)) {
        return std::unexpected("Failed to show qrcode: " + BROOKESIA_DESCRIBE_TO_STR(qrcode));
    }

    return {};
}

std::expected<void, std::string> Emote::function_hide_qrcode()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    auto hide_result = set_obj_visible(GFX_ObjectType::Qrcode, false);
    if (!hide_result) {
        return std::unexpected("Failed to hide qrcode");
    }

    if (!set_obj_visible(GFX_ObjectType::Emoji, true)) {
        BROOKESIA_LOGE("Failed to show emoji");
    }

    return {};
}

std::expected<void, std::string> Emote::function_notify_flush_finished()
{
    // BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_running()) {
        return std::unexpected("Emote is not started");
    }

    auto notify_result = emote_notify_flush_finished(get_native_handle(native_handle_));
    if (notify_result != ESP_OK) {
        return std::unexpected(
                   "Failed to notify flush finished, error: " + std::string(esp_err_to_name(notify_result))
               );
    }

    return {};
}

bool Emote::set_obj_visible(GFX_ObjectType type, bool visible)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD(
        "Params: type(%1%), visible(%2%)", BROOKESIA_DESCRIBE_TO_STR(type), BROOKESIA_DESCRIBE_TO_STR(visible)
    );

    auto gfx_handle = get_native_handle(native_handle_)->gfx_handle;
    BROOKESIA_CHECK_NULL_RETURN(gfx_handle, false, "Invalid gfx handle");

    gfx_emote_lock(gfx_handle);
    lib_utils::FunctionGuard unlock_guard([&]() {
        BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
        gfx_emote_unlock(gfx_handle);
    });

    auto set_objs_visible_func = [&](GFX_ObjectType type, bool visible) {
        auto objs = get_native_objs(native_handle_, type);
        for (auto obj : objs) {
            if (gfx_obj_set_visible(obj, visible) != ESP_OK) {
                BROOKESIA_LOGE(
                    "Failed to set object %1% visible: %2%", BROOKESIA_DESCRIBE_TO_STR(type),
                    BROOKESIA_DESCRIBE_TO_STR(visible)
                );
            };
        }
    };

    // Hide other objects when setting one object visible
    std::vector<GFX_ObjectType> hide_types;
    switch (type) {
    case Emote::GFX_ObjectType::Emoji:
        hide_types.push_back(Emote::GFX_ObjectType::Qrcode);
        break;
    case Emote::GFX_ObjectType::Animation:
        hide_types.push_back(Emote::GFX_ObjectType::Qrcode);
        break;
    case Emote::GFX_ObjectType::Qrcode:
        hide_types.push_back(Emote::GFX_ObjectType::Emoji);
        hide_types.push_back(Emote::GFX_ObjectType::Animation);
        break;
    default:
        break;
    }
    for (auto hide_type : hide_types) {
        set_objs_visible_func(hide_type, false);
    }

    // Set the target object visible
    set_objs_visible_func(type, visible);

    return true;
}

static bool get_native_source_data(const Emote::AssetSource &source, emote_data_t &native_data)
{
    switch (source.type) {
    case Emote::AssetSourceType::Path:
        native_data.type = EMOTE_SOURCE_PATH;
        native_data.source.path = source.source.c_str();
        native_data.flags.mmap_enable = source.flag_enable_mmap;
        break;
    case Emote::AssetSourceType::PartitionLabel:
        native_data.type = EMOTE_SOURCE_PARTITION;
        native_data.source.partition_label = source.source.c_str();
        native_data.flags.mmap_enable = source.flag_enable_mmap;
        break;
    default:
        return false;
    }
    return true;
}

static bool get_native_message_event(const std::string &event, std::string &native_event)
{
    Emote::AssetMessageType event_enum;
    auto event_result = BROOKESIA_DESCRIBE_STR_TO_ENUM(event, event_enum);
    if (!event_result) {
        return false;
    }

    switch (event_enum) {
    case Emote::AssetMessageType::Idle:
        native_event = EMOTE_MGR_EVT_IDLE;
        break;
    case Emote::AssetMessageType::Speak:
        native_event = EMOTE_MGR_EVT_SPEAK;
        break;
    case Emote::AssetMessageType::Listen:
        native_event = EMOTE_MGR_EVT_LISTEN;
        break;
    case Emote::AssetMessageType::Music:
    case Emote::AssetMessageType::System:
        native_event = EMOTE_MGR_EVT_SYS;
        break;
    case Emote::AssetMessageType::User:
        native_event = EMOTE_MGR_EVT_SET;
        break;
    case Emote::AssetMessageType::Battery:
        native_event = EMOTE_MGR_EVT_BAT;
        break;
    default:
        return false;
    }
    return true;
}

static size_t get_pixel_format_bytes(service::dataflow::VisualPixelFormat pixel_format)
{
    switch (pixel_format) {
    case service::dataflow::VisualPixelFormat::RGB565:
        return 2;
    case service::dataflow::VisualPixelFormat::RGB888:
        return 3;
    case service::dataflow::VisualPixelFormat::ARGB8888:
        return 4;
    default:
        return 0;
    }
}

static std::vector<gfx_obj_t *> get_native_objs(void *handle, Emote::GFX_ObjectType type)
{
    auto def_objects = get_native_handle(handle)->def_objects;
    switch (type) {
    case Emote::GFX_ObjectType::Emoji:
        return {def_objects[EMOTE_DEF_OBJ_ANIM_EYE].obj};
    case Emote::GFX_ObjectType::Animation:
        return {def_objects[EMOTE_DEF_OBJ_ANIM_EMERG_DLG].obj};
    case Emote::GFX_ObjectType::Qrcode:
        return {def_objects[EMOTE_DEF_OBJ_QRCODE].obj};
    default:
        return {};
    }
}

#if BROOKESIA_EXPRESSION_EMOTE_ENABLE_AUTO_REGISTER
BROOKESIA_PLUGIN_REGISTER_SINGLETON_WITH_SYMBOL(
    service::ServiceBase, Emote, Emote::get_instance().get_attributes().name, Emote::get_instance(),
    BROOKESIA_EXPRESSION_EMOTE_PLUGIN_SYMBOL
);
#endif

} // namespace esp_brookesia::expression
