/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <memory>
#include <span>
#include <string_view>
#include "esp_err.h"
#include "brookesia/service_helper/expression/emote.hpp"
#include "brookesia/service_manager/dataflow/visual/operation.hpp"
#include "brookesia/service_manager/macro_configs.h"
#include "brookesia/service_manager/service/base.hpp"
#include "brookesia/expression_emote/macro_configs.h"

namespace esp_brookesia::expression {
namespace island { struct ChargeLabel; }

/**
 * @brief Expression service that renders emojis, animations, QR codes, and event messages.
 */
class Emote: public service::ServiceBase {
public:
    static constexpr std::string_view DISPLAY_SOURCE_NAME = "Emote";
    static constexpr std::string_view DISPLAY_SOURCE_ROLE = "expression";

    /**
     * @brief Event-message type alias re-exported from the helper schema.
     */
    using AssetMessageType = service::helper::ExpressionEmote::EventMessageType;
    /**
     * @brief Asset-source type alias re-exported from the helper schema.
     */
    using AssetSourceType = service::helper::ExpressionEmote::AssetSourceType;
    /**
     * @brief Asset-source descriptor alias re-exported from the helper schema.
     */
    using AssetSource = service::helper::ExpressionEmote::AssetSource;
    /**
     * @brief Configuration type alias re-exported from the helper schema.
     */
    using Config = service::helper::ExpressionEmote::Config;

    /**
     * @brief Native graphics object types managed by the emote service.
     */
    enum class GFX_ObjectType {
        Emoji,
        Animation,
        Qrcode,
        Max,
    };

    Emote(const Emote &) = delete;
    Emote(Emote &&) = delete;
    Emote &operator=(const Emote &) = delete;
    Emote &operator=(Emote &&) = delete;

    /**
     * @brief Notify the native backend that the previous flush operation finished.
     *
     * @return `true` on success, or `false` otherwise.
     */
    bool native_notify_flush_finished();
    bool set_music_clip(std::span<const uint8_t> clip);
    void set_music_active(bool active);
    const void *text_font() const;
    void set_before_assets_release_callback(void (*cb)());
    enum class BootFace : uint8_t { Neutral, Idle, Sleepy };
    // Called by the display group. A zero ticket means there is no visible island.
    uint32_t announce_app(const char *name);
    void dismiss_announcement(uint32_t ticket);
    bool offer_power_hint(std::unique_ptr<island::ChargeLabel> label);
    BootFace boot_face() const { return boot_face_.load(); }

    /**
     * @brief Get the process-wide singleton instance.
     *
     * @return Reference to the singleton emote service.
     */
    static Emote &get_instance()
    {
        static Emote instance;
        return instance;
    }

private:
    static std::string get_component_version();

    using Helper = service::helper::ExpressionEmote;

    Emote()
        : service::ServiceBase({
        .name = Helper::get_name().data(),
        .description = "Render and control animated emote expressions.",
        .version = get_component_version(),
        // Emote operations must run on a thread that uses an internal SRAM stack.
#if BROOKESIA_EXPRESSION_EMOTE_ENABLE_WORKER
        .task_scheduler_config = lib_utils::TaskSchedulerStartConfig{
            .worker_configs = {
                lib_utils::ThreadConfig{
                    .name = BROOKESIA_EXPRESSION_EMOTE_WORKER_NAME,
                    .core_id = BROOKESIA_EXPRESSION_EMOTE_WORKER_CORE_ID,
                    .priority = BROOKESIA_EXPRESSION_EMOTE_WORKER_PRIORITY,
                    .stack_size = BROOKESIA_EXPRESSION_EMOTE_WORKER_STACK_SIZE,
                    .stack_in_ext = false,
                },
            },
            .worker_poll_interval_ms = BROOKESIA_EXPRESSION_EMOTE_WORKER_POLL_INTERVAL_MS,
        }
#elif BROOKESIA_SERVICE_MANAGER_SECONDARY_SCHEDULER_ENABLE
        .scheduler_type = ServiceBase::SchedulerType::Secondary
#endif // BROOKESIA_EXPRESSION_EMOTE_ENABLE_WORKER
    })
    {}
    ~Emote() = default;

    bool on_init() override;
    bool on_start() override;
    void on_stop() override;

    std::expected<void, std::string> function_set_config(const boost::json::object &config);
    std::expected<void, std::string> function_load_assets_source(const boost::json::object &source);
    std::expected<void, std::string> function_set_emoji(const std::string &emoji);
    std::expected<void, std::string> function_hide_emoji();
    std::expected<void, std::string> function_set_animation(const std::string &animation);
    std::expected<void, std::string> function_insert_animation(const std::string &animation, double duration_ms);
    std::expected<void, std::string> function_stop_animation();
    std::expected<void, std::string> function_wait_animation_frame_done(double timeout_ms);

    std::expected<void, std::string> function_set_event_msg(const std::string &event, const std::string &message);
    std::expected<void, std::string> function_hide_event_message();
    std::expected<void, std::string> function_set_qrcode(const std::string &qrcode);
    std::expected<void, std::string> function_hide_qrcode();
    std::expected<void, std::string> function_notify_flush_finished();
    std::expected<void, std::string> function_refresh_all();

    std::vector<service::FunctionSchema> get_function_schemas() override
    {
        auto function_schemas = Helper::get_function_schemas();
        return std::vector<service::FunctionSchema>(function_schemas.begin(), function_schemas.end());
    }

    std::vector<service::EventSchema> get_event_schemas() override
    {
        auto event_schemas = Helper::get_event_schemas();
        return std::vector<service::EventSchema>(event_schemas.begin(), event_schemas.end());
    }

    service::ServiceBase::FunctionHandlerMap get_function_handlers() override
    {
        return {
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_1(
                Helper, Helper::FunctionId::SetConfig, boost::json::object,
                function_set_config(PARAM)
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_1(
                Helper, Helper::FunctionId::LoadAssetsSource, boost::json::object,
                function_load_assets_source(PARAM)
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_1(
                Helper, Helper::FunctionId::SetEmoji, std::string,
                function_set_emoji(PARAM)
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_0(
                Helper, Helper::FunctionId::HideEmoji,
                function_hide_emoji()
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_1(
                Helper, Helper::FunctionId::SetAnimation, std::string,
                function_set_animation(PARAM)
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_2(
                Helper, Helper::FunctionId::InsertAnimation, std::string, double,
                function_insert_animation(PARAM1, PARAM2)
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_0(
                Helper, Helper::FunctionId::StopAnimation,
                function_stop_animation()
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_1(
                Helper, Helper::FunctionId::WaitAnimationFrameDone, double,
                function_wait_animation_frame_done(PARAM)
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_2(
                Helper, Helper::FunctionId::SetEventMessage, std::string, std::string,
                function_set_event_msg(PARAM1, PARAM2)
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_0(
                Helper, Helper::FunctionId::HideEventMessage,
                function_hide_event_message()
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_1(
                Helper, Helper::FunctionId::SetQrcode, std::string,
                function_set_qrcode(PARAM)
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_0(
                Helper, Helper::FunctionId::HideQrcode,
                function_hide_qrcode()
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_0(
                Helper, Helper::FunctionId::NotifyFlushFinished,
                function_notify_flush_finished()
            ),
            BROOKESIA_SERVICE_HELPER_FUNC_HANDLER_0(
                Helper, Helper::FunctionId::RefreshAll,
                function_refresh_all()
            ),
        };
    }

    bool set_obj_visible(GFX_ObjectType type, bool visible);
    std::atomic<BootFace> boot_face_{BootFace::Neutral};
    bool setup_display_source();
    void clear_display_source();
    esp_err_t submit_display_frame(int x_start, int y_start, int x_end, int y_end, const void *data);
    bool refresh_native();
    void set_animations_paused(bool paused);

    bool is_configured() const
    {
        return is_configured_;
    }

    Config config_{};

    bool is_configured_ = false;
    std::atomic<bool> display_source_active_{false};
    std::atomic<bool> resume_animations_on_flush_{false};

    bool native_swap_color_bytes_ = false;
    void *native_handle_ = nullptr;
    std::atomic<void (*)()> before_assets_release_cb_{nullptr};
    std::shared_ptr<service::dataflow::VisualOperation> display_operation_;
    esp_brookesia::lib_utils::connection display_source_state_connection_;
    std::string display_output_name_;
    service::dataflow::VisualPixelFormat display_pixel_format_ = service::dataflow::VisualPixelFormat::Unknown;
};

BROOKESIA_DESCRIBE_ENUM(Emote::GFX_ObjectType, Emoji, Animation, Qrcode, Max);

} // namespace esp_brookesia::expression
