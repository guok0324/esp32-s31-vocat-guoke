/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <expected>
#include <mutex>
#include <string_view>

#include "boost/format.hpp"
#include "brookesia/agent_xiaozhi/macro_configs.h"
#if !BROOKESIA_AGENT_XIAOZHI_ENABLE_DEBUG_LOG
#   define BROOKESIA_LOG_DISABLE_DEBUG_TRACE 1
#endif
#include "private/utils.hpp"
#include "private/reply_fence.hpp"
#include <chrono>
#include "brookesia/lib_utils/thread_config.hpp"
#include "brookesia/lib_utils/function_guard.hpp"
#include "brookesia/lib_utils/plugin.hpp"
#include "brookesia/agent_manager/manager.hpp"
#include "esp_mcp_engine.h"
#include "esp_xiaozhi_camera.h"
#include "esp_xiaozhi_chat.h"
#include "esp_xiaozhi_info.h"
#include "esp_xiaozhi_nvs_ops.h"
#include "brookesia/service_helper/system/storage.hpp"
#include "brookesia/agent_xiaozhi/agent_xiaozhi.hpp"

namespace esp_brookesia::agent {

using AudioHelper = service::helper::Audio;
using XiaoZhiHelper = service::helper::XiaoZhi;
using StorageHelper = service::helper::Storage;

constexpr uint32_t INTERRUPTED_SPEAKING_RESET_DELAY_MS = 1000;
constexpr uint32_t OPEN_AUDIO_CHANNEL_DELAY_MS = 5000;

namespace {
std::mutex activation_info_mutex;
ReplyFence reply_fence;
std::atomic_bool retry_reply{false};
std::atomic_bool retry_restore{false};

int64_t reply_clock_ms()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

enum class BindingStatus { Pending, Activated, Unavailable };

constexpr BindingStatus binding_status(const esp_xiaozhi_chat_info_t &info)
{
    if (info.has_activation_code || info.has_activation_challenge) {
        return BindingStatus::Pending;
    }
    return info.has_mqtt_config || info.has_websocket_config ?
           BindingStatus::Activated : BindingStatus::Unavailable;
}

esp_err_t get_activation_info(esp_xiaozhi_chat_info_t &info)
{
    std::lock_guard lock(activation_info_mutex);
    return esp_xiaozhi_chat_get_info(&info);
}

static uint32_t keystore_nvs_handle_counter = 0;
static std::map<uint32_t, std::string> keystore_nvs_nspace_map;
static std::string keystore_nvs_nspace;

std::expected<std::string, std::string> make_keystore_namespace(std::string_view raw_namespace)
{
    auto result = StorageHelper::make_kv_namespace({raw_namespace});
    if (!result) {
        return std::unexpected(
                   (boost::format("Failed to make XiaoZhi keystore namespace '%1%': %2%") %
                    raw_namespace % result.error()).str()
               );
    }
    if (result->hashed) {
        BROOKESIA_LOGW("%1%", result->warning);
    }
    return result->name;
}

std::expected<std::string, std::string> make_keystore_key(std::string_view raw_key)
{
    auto result = StorageHelper::make_kv_key({raw_key});
    if (!result) {
        return std::unexpected(
                   (boost::format("Failed to make XiaoZhi keystore key '%1%': %2%") %
                    raw_key % result.error()).str()
               );
    }
    if (result->hashed) {
        BROOKESIA_LOGW("%1%", result->warning);
    }
    return result->name;
}

nvs_ops_handle_t get_keystore_nvs_handle_by_nspace(std::string nspace)
{
    // Try to find the handle by name space
    for (auto &[counter, _nspace] : keystore_nvs_nspace_map) {
        if (_nspace == nspace) {
            BROOKESIA_LOGD("Found NVS handle '%1%' for namespace '%2%'", counter, nspace);
            return counter;
        }
    }
    // If not found, create a new handle
    auto new_counter = ++keystore_nvs_handle_counter;
    keystore_nvs_nspace_map[new_counter] = nspace;

    BROOKESIA_LOGD("Created new NVS handle '%1%' for namespace '%2%'", new_counter, nspace);

    return new_counter;
}

std::string get_keystore_nspace_by_handle(nvs_ops_handle_t handle)
{
    auto nspace = keystore_nvs_nspace_map.find(handle);
    if (nspace == keystore_nvs_nspace_map.end()) {
        BROOKESIA_LOGW("NVS handle not found, returning empty string");
        return std::string();
    }
    BROOKESIA_LOGD("Found namespace '%1%' for NVS handle '%2%'", nspace->second, handle);

    return nspace->second;
};

esp_err_t on_keystore_nvs_open(const char *name_space, bool read_write, nvs_ops_handle_t *out_handle)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD("Params: name_space(%1%), read_write(%2%)", name_space, read_write);

    BROOKESIA_CHECK_NULL_RETURN(name_space, ESP_FAIL, "Invalid NVS namespace");
    BROOKESIA_CHECK_NULL_RETURN(out_handle, ESP_FAIL, "Invalid NVS handle");

    auto namespace_result = make_keystore_namespace(name_space);
    BROOKESIA_CHECK_FALSE_RETURN(namespace_result, ESP_FAIL, "%1%", namespace_result.error());

    *out_handle = get_keystore_nvs_handle_by_nspace(std::move(namespace_result.value()));

    return ESP_OK;
}

void on_keystore_nvs_close(nvs_ops_handle_t handle)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD("Params: handle(%1%)", handle);
}

esp_err_t on_keystore_nvs_commit(nvs_ops_handle_t handle)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD("Params: handle(%1%)", handle);

    return ESP_OK;
}

esp_err_t on_keystore_nvs_get_str(nvs_ops_handle_t handle, const char *key, char *out_value, size_t *length)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD(
        "Params: handle(%1%), key(%2%), out_value(%3%), length(%4%)", handle, key, reinterpret_cast<void *>(out_value),
        length
    );

    auto nspace = get_keystore_nspace_by_handle(handle);
    BROOKESIA_CHECK_FALSE_RETURN(!nspace.empty(), ESP_FAIL, "NVS handle not found");
    BROOKESIA_CHECK_NULL_RETURN(key, ESP_FAIL, "Invalid key");
    BROOKESIA_CHECK_NULL_RETURN(out_value, ESP_FAIL, "Invalid out value");
    BROOKESIA_CHECK_NULL_RETURN(length, ESP_FAIL, "Invalid length");

    auto key_result = make_keystore_key(key);
    BROOKESIA_CHECK_FALSE_RETURN(key_result, ESP_FAIL, "%1%", key_result.error());
    auto result = StorageHelper::get_key_value<std::string>(nspace, key_result.value());
    if (!result && result.error().find("ESP_ERR_NVS_NOT_FOUND")) {
        BROOKESIA_LOGW("Key '%1%' not found in NVS, returning empty string", key);
        return ESP_ERR_NOT_FOUND;
    }

    BROOKESIA_CHECK_FALSE_RETURN(
        result, ESP_FAIL, "Failed to get (key: %1%) string from NVS: %2%", key, result.error()
    );

    auto out_len = std::min(*length, result.value().size()) + 1;
    strncpy(out_value, result.value().c_str(), out_len - 1);
    out_value[out_len - 1] = '\0';
    *length = out_len;

    BROOKESIA_LOGD("Keystore get '%1%':'%2%'", key, out_value);

    return ESP_OK;
}

esp_err_t on_keystore_nvs_set_str(nvs_ops_handle_t handle, const char *key, const char *value)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD("Params: handle(%1%), key(%2%), value(%3%)", handle, key, value);

    auto nspace = get_keystore_nspace_by_handle(handle);
    BROOKESIA_CHECK_FALSE_RETURN(!nspace.empty(), ESP_FAIL, "NVS handle not found");
    BROOKESIA_CHECK_NULL_RETURN(key, ESP_FAIL, "Invalid key");
    BROOKESIA_CHECK_NULL_RETURN(value, ESP_FAIL, "Invalid value");

    auto key_result = make_keystore_key(key);
    BROOKESIA_CHECK_FALSE_RETURN(key_result, ESP_FAIL, "%1%", key_result.error());
    auto result = StorageHelper::save_key_value(nspace, key_result.value(), value);
    BROOKESIA_CHECK_FALSE_RETURN(
        result, ESP_FAIL, "Failed to set (key: %1%) string to NVS: %2%", key, result.error()
    );

    return ESP_OK;
}

esp_err_t on_keystore_nvs_get_i32(nvs_ops_handle_t handle, const char *key, int32_t *out_value)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD(
        "Params: handle(%1%), key(%2%), out_value(%3%)", handle, key, reinterpret_cast<void *>(out_value)
    );

    auto nspace = get_keystore_nspace_by_handle(handle);
    BROOKESIA_CHECK_FALSE_RETURN(!nspace.empty(), ESP_FAIL, "NVS handle not found");
    BROOKESIA_CHECK_NULL_RETURN(key, ESP_FAIL, "Invalid key");
    BROOKESIA_CHECK_NULL_RETURN(out_value, ESP_FAIL, "Invalid out value");

    auto key_result = make_keystore_key(key);
    BROOKESIA_CHECK_FALSE_RETURN(key_result, ESP_FAIL, "%1%", key_result.error());
    auto result = StorageHelper::get_key_value<int32_t>(nspace, key_result.value());
    if (!result && result.error().find("ESP_ERR_NVS_NOT_FOUND")) {
        BROOKESIA_LOGW("Key '%1%' not found in NVS, returning empty string", key);
        return ESP_ERR_NOT_FOUND;
    }

    *out_value = result.value();

    BROOKESIA_LOGD("Keystore get '%1%':'%2%'", key, *out_value);

    return ESP_OK;
}

esp_err_t on_keystore_nvs_set_i32(nvs_ops_handle_t handle, const char *key, int32_t value)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD("Params: handle(%1%), key(%2%), value(%3%)", handle, key, value);

    auto nspace = get_keystore_nspace_by_handle(handle);
    BROOKESIA_CHECK_FALSE_RETURN(!nspace.empty(), ESP_FAIL, "NVS handle not found");
    BROOKESIA_CHECK_NULL_RETURN(key, ESP_FAIL, "Invalid key");

    auto key_result = make_keystore_key(key);
    BROOKESIA_CHECK_FALSE_RETURN(key_result, ESP_FAIL, "%1%", key_result.error());
    auto result = StorageHelper::save_key_value(nspace, key_result.value(), value);
    BROOKESIA_CHECK_FALSE_RETURN(
        result, ESP_FAIL, "Failed to set (key: %1%) int to NVS: %2%", key, result.error()
    );

    return ESP_OK;
}

esp_err_t on_keystore_nvs_erase_key(nvs_ops_handle_t handle, const char *key)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD("Params: handle(%1%), key(%2%)", handle, key);

    auto nspace = get_keystore_nspace_by_handle(handle);
    BROOKESIA_CHECK_FALSE_RETURN(!nspace.empty(), ESP_FAIL, "NVS handle not found");
    BROOKESIA_CHECK_NULL_RETURN(key, ESP_FAIL, "Invalid key");

    auto key_result = make_keystore_key(key);
    BROOKESIA_CHECK_FALSE_RETURN(key_result, ESP_FAIL, "%1%", key_result.error());
    auto result = StorageHelper::erase_keys(nspace, {key_result.value()});
    BROOKESIA_CHECK_FALSE_RETURN(
        result, ESP_FAIL, "Failed to erase (key: %1%) from NVS: %2%", key, result.error()
    );

    return ESP_OK;
}

esp_err_t on_keystore_nvs_erase_all(nvs_ops_handle_t handle)
{
    BROOKESIA_LOG_TRACE_GUARD();

    BROOKESIA_LOGD("Params: handle(%1%)", handle);

    auto nspace = get_keystore_nspace_by_handle(handle);
    BROOKESIA_CHECK_FALSE_RETURN(!nspace.empty(), ESP_FAIL, "NVS handle not found");

    auto result = StorageHelper::erase_keys(nspace, {});
    BROOKESIA_CHECK_FALSE_RETURN(
        result, ESP_FAIL, "Failed to erase all keys from NVS: %2%", result.error()
    );

    return ESP_OK;
}

} // anonymous namespace

std::string XiaoZhi::get_component_version()
{
    return make_version(
               BROOKESIA_AGENT_XIAOZHI_VER_MAJOR, BROOKESIA_AGENT_XIAOZHI_VER_MINOR,
               BROOKESIA_AGENT_XIAOZHI_VER_PATCH
           );
}

bool XiaoZhi::on_init()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGI(
        "Version: %1%.%2%.%3%", BROOKESIA_AGENT_XIAOZHI_VER_MAJOR, BROOKESIA_AGENT_XIAOZHI_VER_MINOR,
        BROOKESIA_AGENT_XIAOZHI_VER_PATCH
    );

    static const esp_xiaozhi_nvs_ops_t keystore_nvs_callbacks{
        .nvs_open = on_keystore_nvs_open,
        .nvs_close = on_keystore_nvs_close,
        .nvs_commit = on_keystore_nvs_commit,
        .nvs_get_str = on_keystore_nvs_get_str,
        .nvs_set_str = on_keystore_nvs_set_str,
        .nvs_get_i32 = on_keystore_nvs_get_i32,
        .nvs_set_i32 = on_keystore_nvs_set_i32,
        .nvs_erase_key = on_keystore_nvs_erase_key,
        .nvs_erase_all = on_keystore_nvs_erase_all,
    };
    esp_xiaozhi_nvs_ops_register(&keystore_nvs_callbacks);

    return true;
}

void XiaoZhi::on_deinit()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    release_chat();
    mcp_tool_registry_.remove_all_tools();

    esp_xiaozhi_nvs_ops_register(nullptr);
}

std::expected<boost::json::array, std::string> XiaoZhi::function_add_mcp_tools_with_service_function(
    const std::string &service_name, const boost::json::array &function_names
)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: service_name(%1%), function_names(%2%)", service_name, function_names);

    std::vector<std::string> func_names;
    if (!BROOKESIA_DESCRIBE_FROM_JSON(function_names, func_names)) {
        return std::unexpected(std::string("Failed to deserialize function names"));
    }

    auto names = mcp_tool_registry_.add_service_tools(service_name, std::move(func_names));

    return BROOKESIA_DESCRIBE_TO_JSON(names).as_array();
}

std::expected<boost::json::array, std::string> XiaoZhi::function_add_mcp_tools_with_custom_function(
    const boost::json::array &tools
)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: tools(%1%)", BROOKESIA_DESCRIBE_TO_STR(tools));

    std::vector<mcp_utils::CustomTool> custom_tools;
    if (!BROOKESIA_DESCRIBE_FROM_JSON(tools, custom_tools)) {
        return std::unexpected(std::string("Failed to deserialize custom tools"));
    }

    std::vector<std::string> added_tools;
    for (auto &tool : custom_tools) {
        auto name = mcp_tool_registry_.add_custom_tool(std::move(tool));
        added_tools.push_back(name);
    }

    return BROOKESIA_DESCRIBE_TO_JSON(added_tools).as_array();
}

std::expected<void, std::string> XiaoZhi::function_remove_mcp_tools(const boost::json::array &tools)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: tools(%1%)", BROOKESIA_DESCRIBE_TO_STR(tools));

    std::vector<std::string> tool_names;
    if (!BROOKESIA_DESCRIBE_FROM_JSON(tools, tool_names)) {
        return std::unexpected(std::string("Failed to deserialize tool names"));
    }

    for (const auto &tool_name : tool_names) {
        mcp_tool_registry_.remove_tool(tool_name);
    }

    return {};
}

std::expected<std::string, std::string> XiaoZhi::function_explain_image(
    const service::RawBuffer &image, const std::string &question
)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: image(%1%), question(%2%)", image, question);

    char session_url[512]{};
    char session_token[512]{};
    const auto endpoint_result = esp_xiaozhi_chat_get_vision_explain(
        chat_handle_, session_url, sizeof(session_url), session_token, sizeof(session_token));
    std::string_view url = endpoint_result == ESP_OK ? session_url : BROOKESIA_AGENT_XIAOZHI_IMAGE_EXPLAIN_URL;
    const char *token = endpoint_result == ESP_OK ? session_token : BROOKESIA_AGENT_XIAOZHI_IMAGE_EXPLAIN_TOKEN;
    if (endpoint_result == ESP_OK && url == "http://api.xiaozhi.me/vision/explain") {
        url = "https://api.xiaozhi.me/vision/explain";
    }
    if (!url.starts_with("https://")) {
        return std::unexpected("XiaoZhi did not provide an HTTPS image recognition endpoint");
    }

    if (!image_explain_handle_) {
        esp_xiaozhi_camera_config_t camera_config = {
            .explain_url = url.data(),
            .explain_token = token,
        };
        auto create_ret = esp_xiaozhi_camera_create(
                              &camera_config, reinterpret_cast<esp_xiaozhi_camera_handle_t **>(&image_explain_handle_)
                          );
        if (create_ret != ESP_OK) {
            return std::unexpected(
                       std::string("Failed to create image explain: ") + std::string(esp_err_to_name(create_ret))
                   );
        }
    } else {
        auto update_ret = esp_xiaozhi_camera_set_explain_url(
            reinterpret_cast<esp_xiaozhi_camera_handle_t *>(image_explain_handle_), url.data(), token);
        if (update_ret != ESP_OK) {
            return std::unexpected("Failed to update XiaoZhi image recognition endpoint");
        }
    }

    esp_xiaozhi_camera_frame_t camera_frame = {
        .data = image.data_ptr,
        .len = static_cast<size_t>(image.data_size),
    };
    std::vector<uint8_t> response_buffer(BROOKESIA_AGENT_XIAOZHI_IMAGE_EXPLAIN_RESPONSE_BUFFER_SIZE);
    auto response_ptr = reinterpret_cast<char *>(response_buffer.data());
    size_t response_len = 0;
    auto explain_ret = esp_xiaozhi_camera_explain(
                           reinterpret_cast<esp_xiaozhi_camera_handle_t *>(image_explain_handle_), &camera_frame,
                           question.c_str(), response_ptr, response_buffer.size(), &response_len
                       );
    if (explain_ret != ESP_OK) {
        return std::unexpected(
                   std::string("Failed to explain image: ") + std::string(esp_err_to_name(explain_ret))
               );
    }

    auto response_string = std::string(response_ptr, response_len);

    BROOKESIA_LOGD("Response: %1%", response_string);

    return response_string;
}

std::expected<boost::json::object, std::string> XiaoZhi::function_query_binding()
{
    esp_xiaozhi_chat_info_t info{};
    lib_utils::FunctionGuard free_info([&info]() { esp_xiaozhi_chat_free_info(&info); });
    const auto ret = get_activation_info(info);
    if (ret != ESP_OK) {
        return std::unexpected("XiaoZhi activation request failed");
    }
    switch (binding_status(info)) {
    case BindingStatus::Pending:
        return boost::json::object{{"state", "pending"}, {"code", info.activation_code ? info.activation_code : ""}};
    case BindingStatus::Activated:
        return boost::json::object{{"state", "activated"}};
    case BindingStatus::Unavailable:
        return std::unexpected("XiaoZhi did not return activation or transport information");
    }
    return std::unexpected("Unknown XiaoZhi binding status");
}

bool XiaoZhi::on_activate()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    auto check_activation_task = [this]() {
        BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

        BROOKESIA_LOGI("Checking activation info...");

        esp_xiaozhi_chat_info_t info{};
        lib_utils::FunctionGuard free_info_guard([&info]() { esp_xiaozhi_chat_free_info(&info); });
        auto ret = get_activation_info(info);
        BROOKESIA_CHECK_ESP_ERR_RETURN(
            ret, true, "Failed to get info, retry in %1% ms", BROOKESIA_AGENT_XIAOZHI_GET_HTTP_INFO_INTERVAL_MS
        );

        const auto status = binding_status(info);
        if (status == BindingStatus::Unavailable) {
            BROOKESIA_LOGW("No activation or transport information; will retry");
            return true;
        }
        if (status == BindingStatus::Activated) {
            BROOKESIA_LOGI("No activation code or challenge found, activate successfully");
            set_chat_info(ChatInfo{
                .has_mqtt_config = info.has_mqtt_config,
                .has_websocket_config = info.has_websocket_config,
            });
            trigger_general_event(GeneralEvent::Activated);
            return false;
        }

        BROOKESIA_LOGW("Activation required: code available=%1%, retry in %2% ms",
                       info.has_activation_code, BROOKESIA_AGENT_XIAOZHI_GET_HTTP_INFO_INTERVAL_MS);

        auto result = publish_event(BROOKESIA_DESCRIBE_TO_STR(XiaoZhiHelper::EventId::ActivationCodeReceived),
        service::EventItemMap{
            {
                "Code",
                std::string(info.activation_code ? info.activation_code : "")
            }
        });
        BROOKESIA_CHECK_FALSE_RETURN(result, true, "Failed to publish activation code received event, retry later");

        return true;
    };
    if (check_activation_task()) {
        auto task_scheduler = get_task_scheduler();
        BROOKESIA_CHECK_NULL_RETURN(task_scheduler, false, "Scheduler is not available");
        auto task_result = task_scheduler->post_periodic(
                               check_activation_task, BROOKESIA_AGENT_XIAOZHI_GET_HTTP_INFO_INTERVAL_MS,
                               &get_chat_info_task_, get_state_task_group()
                           );
        BROOKESIA_CHECK_FALSE_RETURN(task_result, false, "Failed to post task function");
    }

    return true;
}

bool XiaoZhi::on_startup()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    // The chat SDK borrows the engine. Keep ownership here even when init
    // fails after registration, so only one path ever destroys the tools.
    BROOKESIA_CHECK_FALSE_RETURN(!mcp_engine_, false, "Previous chat still active");
    esp_mcp_t *mcp_engine = nullptr;
    auto ret_create = esp_mcp_create(&mcp_engine);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret_create, false, "Failed to create MCP engine");
    mcp_engine_ = mcp_engine;
    lib_utils::FunctionGuard startup_guard([this]() { release_chat(); });
    BROOKESIA_CHECK_ESP_ERR_RETURN(
        esp_mcp_set_xiaozhi_compatibility(mcp_engine, true), false,
        "Failed to configure XiaoZhi MCP protocol");

    auto mcp_handles = mcp_tool_registry_.generate_tools();
    lib_utils::FunctionGuard remaining_tools([&mcp_handles]() {
        for (auto handle : mcp_handles) {
            if (handle) esp_mcp_tool_destroy(reinterpret_cast<esp_mcp_tool_t *>(handle));
        }
    });
    for (auto &handle : mcp_handles) {
        auto ret_add = esp_mcp_add_tool(mcp_engine, reinterpret_cast<esp_mcp_tool_t *>(handle));
        BROOKESIA_CHECK_ESP_ERR_RETURN(ret_add, false, "Failed to add MCP tool");
        handle = nullptr; // Transferred to the engine on success.
    }
    remaining_tools.release();
    BROOKESIA_LOGI("XiaoZhi MCP installed %1% handles", mcp_handles.size());

    // Register agent event handler
    auto agent_event_handler = +[](void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
        BROOKESIA_LOG_TRACE_GUARD();
        auto self = static_cast<XiaoZhi *>(arg);
        BROOKESIA_CHECK_NULL_EXIT(self, "Invalid context");
        BROOKESIA_CHECK_FALSE_EXIT(self->on_agent_event(event_id), "Failed to on agent event");
    };
    auto ret_register = esp_event_handler_instance_register(
                            ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID, agent_event_handler, this, &agent_event_instance_
                        );
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret_register, false, "Failed to register agent event handler");

    // Initialize chat
    esp_xiaozhi_chat_config_t chat_config = ESP_XIAOZHI_CHAT_DEFAULT_CONFIG();
    chat_config.audio_callback = +[](const uint8_t *data, int len, void *ctx) {
        // BROOKESIA_LOG_TRACE_GUARD();
        auto self = static_cast<XiaoZhi *>(ctx);
        BROOKESIA_CHECK_NULL_EXIT(self, "Invalid context");
        BROOKESIA_CHECK_FALSE_EXIT(self->on_chat_data(data, static_cast<size_t>(len)), "Failed to on chat data");
    };
    chat_config.audio_callback_ctx = this;
    chat_config.event_callback = +[](esp_xiaozhi_chat_event_t event, void *event_data, void *ctx) {
        // BROOKESIA_LOG_TRACE_GUARD();
        auto self = static_cast<XiaoZhi *>(ctx);
        BROOKESIA_CHECK_NULL_EXIT(self, "Invalid context");
        BROOKESIA_CHECK_FALSE_EXIT(self->on_chat_event(
                                       static_cast<uint8_t>(event), event_data
                                   ), "Failed to on chat event");
    };
    chat_config.audio_type = ESP_XIAOZHI_CHAT_AUDIO_TYPE_OPUS;
    chat_config.event_callback_ctx = this;
    chat_config.has_mqtt_config = get_chat_info().has_mqtt_config;
    chat_config.has_websocket_config = get_chat_info().has_websocket_config;
    chat_config.mcp_engine = mcp_engine;
    chat_config.owns_mcp_engine = false;
    auto ret_init = esp_xiaozhi_chat_init(&chat_config, &chat_handle_);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret_init, false, "Failed to init chat");

    is_xiaozhi_initialized_ = true;

    auto ret = esp_xiaozhi_chat_start(chat_handle_);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to start chat");

    is_xiaozhi_started_ = true;

    startup_guard.release();

    return true;
}

void XiaoZhi::on_shutdown()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    auto task_scheduler = get_task_scheduler();
    // Cancel periodic tasks first to prevent use-after-free
    if (get_chat_info_task_ != 0) {
        if (task_scheduler) {
            task_scheduler->cancel(get_chat_info_task_);
        }
        get_chat_info_task_ = 0;
    }
    if (open_audio_channel_task_ != 0) {
        if (task_scheduler) {
            task_scheduler->cancel(open_audio_channel_task_);
        }
        open_audio_channel_task_ = 0;
    }

    release_chat();
    trigger_general_event(GeneralEvent::Stopped);
}

void XiaoZhi::release_chat()
{
    reply_fence.cancel();
    if (agent_event_instance_) {
        esp_event_handler_instance_unregister(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID, agent_event_instance_);
        agent_event_instance_ = nullptr;
    }
    if (is_xiaozhi_started()) {
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(esp_xiaozhi_chat_stop(chat_handle_), {}, {
            BROOKESIA_LOGE("Failed to stop xiaozhi");
        });
        is_xiaozhi_started_ = false;
    }
    if (is_xiaozhi_initialized()) {
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(esp_xiaozhi_chat_deinit(chat_handle_), {}, {
            BROOKESIA_LOGE("Failed to deinit xiaozhi");
        });
        is_xiaozhi_initialized_ = false;
    }
    if (mcp_engine_) {
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(esp_mcp_destroy(mcp_engine_), {}, {
            BROOKESIA_LOGE("Failed to destroy MCP engine");
        });
        mcp_engine_ = nullptr;
    }
    if (image_explain_handle_) {
        BROOKESIA_CHECK_ESP_ERR_EXECUTE(esp_xiaozhi_camera_destroy(
                                            reinterpret_cast<esp_xiaozhi_camera_handle_t *>(image_explain_handle_)
        ), {}, {
            BROOKESIA_LOGE("Failed to destroy image explain");
        });
        image_explain_handle_ = nullptr;
    }
    chat_handle_ = 0;
    is_xiaozhi_audio_channel_opened_ = false;
}

// Optional product actions. Never use a caption (or a generic speaking=false)
// as evidence that the model invoked End or that a reply finished.
extern "C" void vocat_xiaozhi_new_turn(const char *utterance) __attribute__((weak));
extern "C" void vocat_xiaozhi_reply_started(uint32_t token) __attribute__((weak));
extern "C" bool vocat_xiaozhi_reply_finished(uint32_t token) __attribute__((weak));

bool XiaoZhi::on_interrupt_speaking()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGI(
        "Interrupt XiaoZhi speaking: audio_channel_opened(%1%)",
        is_xiaozhi_audio_channel_opened()
    );

    BROOKESIA_CHECK_FALSE_RETURN(is_xiaozhi_audio_channel_opened(), false, "Audio channel is not opened");

    auto ret = esp_xiaozhi_chat_send_abort_speaking(
                   chat_handle_, ESP_XIAOZHI_CHAT_ABORT_SPEAKING_REASON_WAKE_WORD_DETECTED
               );
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to abort speaking");

    reply_fence.cancel();
    if (vocat_xiaozhi_new_turn) vocat_xiaozhi_new_turn(nullptr);
    BROOKESIA_LOGI("TTS interrupted: end decision cancelled");
    reset_interrupted_speaking();
    // Interrupt invalidates the reply, so a later STOP cannot clear speaking
    // for us. Manual input still belongs to Base::do_manual_start_listening.
    set_speaking(false);
    if (get_chat_mode() != ChatMode::Manual) {
        set_listening(true);
    }
    BROOKESIA_LOGI("Interrupted XiaoZhi speaking");

    return true;
}

bool XiaoZhi::on_manual_start_listening()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(is_xiaozhi_audio_channel_opened(), false, "Audio channel is not opened");

    auto ret = esp_xiaozhi_chat_send_start_listening(chat_handle_, ESP_XIAOZHI_CHAT_LISTENING_MODE_MANUAL);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to start listening");

    return true;
}

bool XiaoZhi::on_manual_stop_listening()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_CHECK_FALSE_RETURN(is_xiaozhi_audio_channel_opened(), false, "Audio channel is not opened");

    auto ret = esp_xiaozhi_chat_send_stop_listening(chat_handle_);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to stop listening");

    return true;
}

bool XiaoZhi::on_sleep()
{
    reply_fence.cancel();
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!is_xiaozhi_audio_channel_opened()) {
        trigger_general_event(GeneralEvent::Slept);
        return true;
    }

    auto ret = esp_xiaozhi_chat_close_audio_channel(chat_handle_);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to close audio channel");

    return true;
}

bool XiaoZhi::on_wakeup()
{
    reply_fence.cancel();
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    auto get_format_str = [](AudioHelper::CodecFormat format) {
        switch (format) {
        case AudioHelper::CodecFormat::OPUS:
            return "opus";
        case AudioHelper::CodecFormat::G711A:
            return "g711a";
        default:
            return "pcm";
        }
    };
    auto &audio_config = get_audio_config();
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_xiaozhi_chat_audio_t chat_audio = {
        .format = get_format_str(audio_config.decoder.type),
        .sample_rate = static_cast<int>(audio_config.decoder.general.sample_rate),
        .channels = static_cast<int>(audio_config.decoder.general.channels),
        .frame_duration = static_cast<int>(audio_config.decoder.general.frame_duration),
    };
#pragma GCC diagnostic pop

    auto ret = esp_xiaozhi_chat_open_audio_channel(chat_handle_, &chat_audio, nullptr, 0);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to open audio channel");

    return true;
}

bool XiaoZhi::on_encoder_data_ready(const uint8_t *data, size_t data_size)
{
    // BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    // BROOKESIA_LOGD("Params: data(%1%), data_size(%2%)", data, data_size);

    if (!is_xiaozhi_audio_channel_opened()) {
        // BROOKESIA_LOGD("XiaoZhi is not started, skip");
        return true;
    }

    auto ret = esp_xiaozhi_chat_send_audio_data(chat_handle_, reinterpret_cast<const char *>(data), data_size);
    BROOKESIA_CHECK_ESP_ERR_RETURN(ret, false, "Failed to send audio data");

    return true;
}

bool XiaoZhi::on_agent_event(int32_t event_id)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: event_id(%1%)", event_id);

    std::function<void(void)> task_func;

    // Will be executed when the function exits
    lib_utils::FunctionGuard post_task_guard([this, &task_func]() {
        BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
        if (task_func) {
            auto scheduler = get_task_scheduler();
            BROOKESIA_CHECK_NULL_EXIT(scheduler, "Scheduler is not available");
            auto group = get_state_task_group();
            auto result = scheduler->post(task_func, nullptr, group);
            BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to post task function");
        }
    });

    switch (event_id) {
    case ESP_XIAOZHI_CHAT_EVENT_CONNECTED: {
        BROOKESIA_LOGI("connected");
        task_func = [this]() {
            BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

            // Skip if XiaoZhi is stopped
            if (!is_xiaozhi_started()) {
                BROOKESIA_LOGW("XiaoZhi is not started, skip");
                return;
            }

            // Trigger general event to start agent, then stay in Slept state (audio channel closed)
            // until the user explicitly wakes the assistant via wake word ("你好小智").
            trigger_general_event(GeneralEvent::Started);
            trigger_general_event(GeneralEvent::Slept);
        };
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_DISCONNECTED:
        reply_fence.cancel();
        BROOKESIA_LOGI("disconnected");
        is_xiaozhi_audio_channel_opened_.store(false);
        task_func = [this]() {
            BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
            trigger_general_event(GeneralEvent::Stopped);
        };
        break;
    case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_OPENED: {
        retry_restore.store(false);
        BROOKESIA_LOGI("audio channel opened");
        is_xiaozhi_audio_channel_opened_.store(true);
        task_func = [this]() {
            BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
            trigger_general_event(GeneralEvent::Awake);
        };
        int mode = -1;
        switch (get_chat_mode()) {
        case ChatMode::HalfDuplex:
            mode = ESP_XIAOZHI_CHAT_LISTENING_MODE_REALTIME;
            break;
        case ChatMode::RealTime:
            mode = ESP_XIAOZHI_CHAT_LISTENING_MODE_REALTIME;
            break;
        default:
            break;
        }
        if (mode != -1) {
            auto ret = esp_xiaozhi_chat_send_start_listening(chat_handle_, mode);
            BROOKESIA_CHECK_ESP_ERR_EXECUTE(ret, {
                task_func = [this]()
                {
                    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
                    trigger_general_event(GeneralEvent::Stopped);
                };
                return false;
            }, {
                BROOKESIA_LOGE("Failed to start listening");
            });
        }
        // std::string wake_word = BROOKESIA_AGENT_XIAOZHI_WAKE_WORD;
        // if (wake_word.empty()) {
        //     auto wake_words = get_wake_words();
        //     if (!wake_words.empty()) {
        //         wake_word = wake_words[0];
        //     }
        // }
        // if (!wake_word.empty()) {
        //     auto ret = esp_xiaozhi_chat_send_wake_word(chat_handle_, wake_word.c_str());
        //     BROOKESIA_CHECK_ESP_ERR_EXECUTE(ret, {}, {
        //         BROOKESIA_LOGE("Failed to send wake word");
        //     });
        // }
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_CLOSED:
        reply_fence.cancel();
        BROOKESIA_LOGI("audio channel closed");
        task_func = [this]() {
            BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
            if (is_general_action_running(GeneralAction::Sleep)) {
                trigger_general_event(GeneralEvent::Slept);
            }
        };
        is_xiaozhi_audio_channel_opened_.store(false);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_AUDIO_DATA_INCOMING:
        BROOKESIA_LOGI("audio data incoming");
        break;
    case ESP_XIAOZHI_CHAT_EVENT_SERVER_GOODBYE:
        reply_fence.cancel();
        BROOKESIA_LOGI("server goodbye");
        task_func = [this]() {
            BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
            trigger_general_event(GeneralEvent::Slept);
        };
        break;
    default:
        BROOKESIA_LOGW("unknown event: %d", event_id);
        break;
    }

    return true;
}

extern "C" bool vocat_xiaozhi_repeated_music_caption(const char *) __attribute__((weak));
extern "C" bool vocat_xiaozhi_drop_tts_audio() __attribute__((weak));

bool XiaoZhi::on_chat_data(const uint8_t *data, size_t len)
{
    // BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    // BROOKESIA_LOGD("Params: data(%1%), len(%2%)", data, len);

    if (!is_xiaozhi_audio_channel_opened()) {
        BROOKESIA_LOGD("XiaoZhi is not started, skip");
        return true;
    }

    if (vocat_xiaozhi_drop_tts_audio && vocat_xiaozhi_drop_tts_audio()) {
        return true;
    }

    const uint32_t token = reply_fence.enter_packet(reply_clock_ms());
    bool submitted = false;
    const bool fed = feed_audio_decoder_data(data, len, submitted);
    reply_fence.leave_packet(token, reply_clock_ms(), submitted, get_audio_config().decoder.general.frame_duration);
    BROOKESIA_CHECK_FALSE_RETURN(fed, false, "Failed to feed audio data");

    return true;
}

// The product's existing maintenance tick retries failed dispatches once per
// tick, not recursively on a saturated queue. An idle system posts nothing.
extern "C" void vocat_xiaozhi_retry_reply(bool restore)
{
    restore = retry_restore.exchange(false) || restore;
    if (!retry_reply.exchange(false) && !restore) return;
    XiaoZhi::get_instance().retry_reply_transition(restore);
}

void XiaoZhi::retry_reply_transition(bool restore)
{
    if (!is_xiaozhi_audio_channel_opened()) return;
    auto scheduler = get_task_scheduler();
    const auto token = reply_fence.current();
    if (!token && !restore) return;
    if (!scheduler || !scheduler->post([this, token, restore]() {
        if (token) {
            complete_reply(token);
        } else if (restore && !reply_fence.current() && !is_speaking() && is_xiaozhi_audio_channel_opened() &&
                   !is_general_action_running(GeneralAction::Sleep) && !is_general_action_running(GeneralAction::Stop)) {
            if (!set_listening(true)) BROOKESIA_LOGW("Failed to recover listening");
        }
    }, nullptr, get_event_task_group())) {
        if (restore) retry_restore.store(true);
        retry_reply.store(true);
    }
}

// Serialized on the existing agent event group. Only the current reply may
// transition once. The normal wire STOP and the lost-STOP repair share this path.
void XiaoZhi::complete_reply(uint32_t token)
{
    if (!is_xiaozhi_audio_channel_opened() || is_general_action_running(GeneralAction::Sleep)) return;
    const auto check = reply_fence.check(token, reply_clock_ms());
    if (check.wait_ms < 0) return;
    if (check.wait_ms > 0) {
        auto scheduler = get_task_scheduler();
        if (!scheduler || !scheduler->post_delayed([this, token]() {
            complete_reply(token);
        }, check.wait_ms, nullptr, get_event_task_group())) {
            retry_reply.store(true);
            BROOKESIA_LOGE("TTS recheck not queued");
        }
        return;
    }
    BROOKESIA_LOGI("TTS complete seq=%1% stop=%2% packets=%3% errors=%4% idle_ms=%5%",
                   token, static_cast<unsigned>(check.stopped), check.packets, check.errors, check.idle_ms);
    if (!reply_fence.matches(token)) return;
    const bool ending = vocat_xiaozhi_reply_finished && vocat_xiaozhi_reply_finished(token);
    if (!reply_fence.matches(token)) return;
    if (!set_speaking(false)) BROOKESIA_LOGW("Failed to end speaking");
    if (!ending && is_xiaozhi_audio_channel_opened() && !is_general_action_running(GeneralAction::Sleep)) {
        if (!set_listening(true)) BROOKESIA_LOGW("Failed to resume listening");
    }
}

bool XiaoZhi::on_chat_event(uint8_t event, void *event_data)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: event(%1%), event_data(%2%)", event, event_data);

    std::function<void(void)> task_func;

    auto chat_event = static_cast<esp_xiaozhi_chat_event_t>(event);
    switch (chat_event) {
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_SPEECH_STARTED: {
        if (!is_xiaozhi_audio_channel_opened()) break;
        const auto token = reply_fence.start(reply_clock_ms());
        if (vocat_xiaozhi_reply_started) vocat_xiaozhi_reply_started(token);
        BROOKESIA_LOGI("TTS start seq=%1%", token);
        task_func = [this, token]() {
            if (reply_fence.current() != token || !is_xiaozhi_audio_channel_opened()) return;
            if (!set_listening(false)) BROOKESIA_LOGW("Failed to set listening to false");
            if (!set_speaking(true)) BROOKESIA_LOGW("Failed to set speaking to true");
            complete_reply(token); // arm a single renewable loss guard, not a fixed reply timeout
        };
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_SPEECH_STOPPED: {
        const auto token = reply_fence.stop(reply_clock_ms());
        BROOKESIA_LOGI("TTS stop seq=%1%", token);
        if (token) task_func = [this, token]() { complete_reply(token); };
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_TEXT: {
        BROOKESIA_CHECK_NULL_RETURN(event_data, false, "Invalid event data");
        auto text_data = *static_cast<esp_xiaozhi_chat_text_data_t *>(event_data);
        if (text_data.role == ESP_XIAOZHI_CHAT_TEXT_ROLE_ASSISTANT) {
            reply_fence.sentence(reply_clock_ms());
            if (vocat_xiaozhi_repeated_music_caption &&
                vocat_xiaozhi_repeated_music_caption(text_data.text)) break;
        } else if (text_data.text && text_data.text[0] && vocat_xiaozhi_new_turn) {
            // Cancel stale decisions synchronously, before asynchronous caption
            // delivery can race a new tools/call on the transport thread.
            retry_restore.store(false);
            vocat_xiaozhi_new_turn(text_data.text);
        }
        BROOKESIA_LOGD("Chat role: %1%, text: %2%", static_cast<int>(text_data.role), text_data.text);
        task_func = [this, role = text_data.role, text = std::string(text_data.text)]() {
            BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
            std::string role_str;
            bool result = false;
            if (role == ESP_XIAOZHI_CHAT_TEXT_ROLE_ASSISTANT) {
                role_str = "Agent";
                result = set_agent_speaking_text(text);
            } else {
                role_str = "User";
                result = set_user_speaking_text(text);
            }
            BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to set %1% speaking text: %2%", role_str, text);
        };
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_EMOJI: {
        BROOKESIA_CHECK_NULL_RETURN(event_data, false, "Invalid emoji data");
        auto emoji = static_cast<char *>(event_data);
        BROOKESIA_LOGI("Chat emoji: %1%", emoji);
        task_func = [this, emoji = std::string(emoji)]() {
            BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
            auto result = set_emote(emoji);
            BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to set emote");
        };
        break;
    }
    default:
        break;
    }

    if (task_func) {
        auto scheduler = get_task_scheduler();
        bool result;
        if (scheduler && chat_event == ESP_XIAOZHI_CHAT_EVENT_CHAT_SPEECH_STARTED) {
            // A rejected START must retry the transition itself, not just its
            // deadline: half-duplex listening would otherwise discard all TTS.
            result = scheduler->post(task_func, nullptr, get_event_task_group());
            if (!result) {
                BROOKESIA_LOGW("TTS start dispatch retry");
                result = scheduler->post_delayed(std::move(task_func), 10, nullptr, get_event_task_group());
            }
        } else {
            result = scheduler && scheduler->post(std::move(task_func), nullptr, get_event_task_group());
        }
        if (!result && reply_fence.current()) retry_reply.store(true);
        BROOKESIA_CHECK_FALSE_RETURN(result, false, "Failed to post task function");
    }

    return true;
}

void XiaoZhi::set_chat_info(const ChatInfo &chat_info)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: chat_info(%1%)", BROOKESIA_DESCRIBE_TO_STR(chat_info));

    chat_info_ = chat_info;
}

#if BROOKESIA_AGENT_XIAOZHI_ENABLE_AUTO_REGISTER
BROOKESIA_PLUGIN_REGISTER_SINGLETON(
    Base, XiaoZhi, XiaoZhi::get_instance().get_attributes().get_name(), XiaoZhi::get_instance()
);
BROOKESIA_PLUGIN_REGISTER_SINGLETON_WITH_SYMBOL(
    service::ServiceBase, XiaoZhi, XiaoZhi::get_instance().get_attributes().get_name(), XiaoZhi::get_instance(),
    BROOKESIA_AGENT_XIAOZHI_PLUGIN_SYMBOL
);
#endif

} // namespace esp_brookesia::agent
