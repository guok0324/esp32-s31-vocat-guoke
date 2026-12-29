file(GLOB_RECURSE SRCS "${CMAKE_CURRENT_LIST_DIR}/*.cpp" "${CMAKE_CURRENT_LIST_DIR}/*.c")
set(EMBEDDED_FILES "")

if (CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH)
    if (NOT EXISTS ${CMAKE_CURRENT_LIST_DIR}/${CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH})
        message(FATAL_ERROR "Coze Private Key file not found: ${CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH}")
    endif()
    list(APPEND EMBEDDED_FILES ${CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH})
    message(STATUS "Coze Private Key Path: ${CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH}")
endif()

set(BOARD_REQUIREMENTS "")
if(CONFIG_ESP_BOARD_ESP32_S31_VOCAT)
    list(APPEND BOARD_REQUIREMENTS esp_driver_ledc esp_driver_touch_sens esp_driver_usb_serial_jtag esp_hal_usb
         espressif__esp_h264 espressif__esp_muxer espressif__esp_extractor espressif__esp_audio_codec)
endif()

idf_component_register(
    SRCS ${SRCS}
    INCLUDE_DIRS "."
    PRIV_REQUIRES ${BOARD_REQUIREMENTS}
    EMBED_TXTFILES ${EMBEDDED_FILES}
)

target_add_binary_data(${COMPONENT_LIB} "../littlefs/xiaozhi/vocat_alarm.mp3" BINARY)

# Bound VoCat's app image size without changing hot audio/display/video-decode pipeline optimization.
if(CONFIG_ESP_BOARD_ESP32_S31_VOCAT)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
    # S31 has a shared cache but a separate branch predictor on each core.
    if(CONFIG_IDF_TARGET_ESP32S31 AND CONFIG_ESP_IPC_ENABLE AND NOT CONFIG_FREERTOS_UNICORE
       AND NOT CONFIG_SPI_FLASH_ROM_IMPL AND "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}" STREQUAL "6.1.0")
        set_source_files_properties(modules/diag/flash_peer_guard.c PROPERTIES COMPILE_DEFINITIONS VOCAT_FLASH_PEER_GUARD=1)
        target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_ipc_call_nonblocking")
    endif()
    idf_build_get_property(vocat_python PYTHON)
    set(vocat_web_dir "${CMAKE_CURRENT_LIST_DIR}/modules/web")
    set(vocat_web_asset "${CMAKE_CURRENT_BINARY_DIR}/web_console_gzip.hpp")
    add_custom_command(
        OUTPUT "${vocat_web_asset}"
        COMMAND "${vocat_python}" "${vocat_web_dir}/pack_web_console.py"
                "${vocat_web_dir}/web_console_html.hpp" "${vocat_web_asset}"
        DEPENDS "${vocat_web_dir}/web_console_html.hpp" "${vocat_web_dir}/pack_web_console.py"
        VERBATIM
    )
    target_sources(${COMPONENT_LIB} PRIVATE "${vocat_web_asset}")
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

    set_source_files_properties(
        main.cpp
        modules/ai_agents.cpp
        modules/alarm/alarm_manager.cpp
        modules/audio/wake_word_model.cpp
        modules/cloud/cloud_client.cpp
        modules/cloud/intercom.cpp
        modules/cloud/monitor_history.cpp
        modules/config/watch_config.cpp
        modules/diag/i2c_probe.cpp
        modules/display/display.cpp
        modules/display/screens/alarm_weather.cpp
        modules/display/screens/album.cpp
        modules/display/screens/ambient_bg.cpp
        modules/display/screens/apps_extra.cpp
        modules/display/screens/camera.cpp
        modules/display/screens/control_center.cpp
        modules/display/screens/doodle_mail.cpp
        modules/display/screens/emote.cpp
        modules/display/screens/files.cpp
        modules/display/screens/game_hub.cpp
        modules/display/screens/launcher.cpp
        modules/display/screens/memo_woodfish.cpp
        modules/display/screens/minus_one.cpp
        modules/display/screens/music.cpp
        modules/display/screens/netease.cpp
        modules/display/screens/notifications.cpp
        modules/display/screens/settings.cpp
        modules/display/screens/wifi_list.cpp
        modules/display/screens/wifi_setup.cpp
        modules/display/ui/ime_client.cpp
        modules/display/ui/round_keyboard.cpp
        modules/display/ui/ui_theme.cpp
        modules/display/ui/ui_transition.cpp
        modules/display/ui/ui_widgets.cpp
        modules/doodle/doodle_store.cpp
        modules/game/game_stats.cpp
        modules/general_services.cpp
        modules/hardware/status_led.cpp
        modules/media/music_downloader.cpp
        modules/media/music_session.cpp
        modules/media/netease_cache.cpp
        modules/memo/memo_manager.cpp
        modules/power/battery.cpp
        modules/power/clock_sync.cpp
        modules/profiler.cpp
        modules/storage/sd_card.cpp
        modules/storage/storage_manager.cpp
        modules/storage/usb_transfer.cpp
        modules/weather/weather_service.cpp
        modules/web/web_console.cpp
        modules/wifi_provisioning.cpp
        PROPERTIES COMPILE_OPTIONS "-Os"
    )
    set_property(SOURCE
        main.cpp
        modules/alarm/alarm_manager.cpp
        modules/ai_agents.cpp
        modules/cloud/cloud_client.cpp
        modules/cloud/intercom.cpp
        modules/cloud/monitor_history.cpp
        modules/config/watch_config.cpp
        modules/diag/i2c_probe.cpp
        modules/display/display.cpp
        modules/display/screens/alarm_weather.cpp
        modules/display/screens/album.cpp
        modules/display/screens/apps_extra.cpp
        modules/display/screens/camera.cpp
        modules/display/screens/control_center.cpp
        modules/display/screens/doodle_mail.cpp
        modules/display/screens/files.cpp
        modules/display/screens/game_hub.cpp
        modules/display/screens/launcher.cpp
        modules/display/screens/memo_woodfish.cpp
        modules/display/screens/minus_one.cpp
        modules/display/screens/music.cpp
        modules/display/screens/netease.cpp
        modules/display/screens/notifications.cpp
        modules/display/screens/settings.cpp
        modules/display/screens/wifi_list.cpp
        modules/display/screens/wifi_setup.cpp
        modules/display/ui/ime_client.cpp
        modules/display/ui/round_keyboard.cpp
        modules/display/ui/ui_theme.cpp
        modules/display/ui/ui_widgets.cpp
        modules/doodle/doodle_store.cpp
        modules/game/game_stats.cpp
        modules/general_services.cpp
        modules/hardware/status_led.cpp
        modules/media/netease_cache.cpp
        modules/media/music_downloader.cpp
        modules/media/music_session.cpp
        modules/memo/memo_manager.cpp
        modules/power/battery.cpp
        modules/power/clock_sync.cpp
        modules/profiler.cpp
        modules/storage/sd_card.cpp
        modules/storage/storage_manager.cpp
        modules/storage/usb_transfer.cpp
        modules/weather/weather_service.cpp
        modules/web/web_console.cpp
        modules/wifi_provisioning.cpp
        APPEND PROPERTY COMPILE_OPTIONS "-Oz")
endif()

if(CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_H_RES EQUAL 360 AND
        CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_V_RES EQUAL 360)
    if(CONFIG_ESP_BOARD_ESP32_S31_VOCAT)
        set(vocat_boot_raw "${CMAKE_CURRENT_LIST_DIR}/animation_assets/vocat_boot_frames.bin")
        set(vocat_boot_packed "${CMAKE_CURRENT_BINARY_DIR}/vocat_boot_frames.zlib")
        file(SIZE "${vocat_boot_raw}" vocat_boot_size)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${vocat_boot_raw}")
        add_custom_command(
            OUTPUT "${vocat_boot_packed}"
            COMMAND "${vocat_python}" -c
                "import pathlib,sys,zlib; pathlib.Path(sys.argv[2]).write_bytes(zlib.compress(pathlib.Path(sys.argv[1]).read_bytes(), 9))"
                "${vocat_boot_raw}" "${vocat_boot_packed}"
            DEPENDS "${vocat_boot_raw}"
            VERBATIM
        )
        target_add_binary_data(${COMPONENT_LIB} "${vocat_boot_packed}" BINARY RENAME_TO vocat_boot_frames_bin)
        set_property(SOURCE modules/display/display.cpp APPEND PROPERTY
            COMPILE_DEFINITIONS VOCAT_BOOT_UNPACKED_BYTES=${vocat_boot_size})
    else()
        target_add_binary_data(${COMPONENT_LIB} "animation_assets/vocat_boot_frames.bin" BINARY)
    endif()
    target_add_binary_data(${COMPONENT_LIB} "animation_assets/vocat_music_frames.bin" BINARY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE VOCAT_CANVAS_ANIMATIONS=1)
endif()

littlefs_create_partition_image(littlefs_data ../littlefs FLASH_IN_PROJECT)

set(ASSETS_PARTITION_NAME "anim_icon")
set(ASSETS_BIN_NAME ${ASSETS_PARTITION_NAME})
set(SUPPORTED_RESOLUTIONS "320_240" "360_360" "1024_600")
set(DEFAULT_RESOLUTION "320_240")
set(RESOLUTION "${CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_H_RES}_${CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_V_RES}")
# Use an exact asset resolution when available. Otherwise, choose the largest supported
# resolution that does not exceed the configured panel size, then fall back to the default.
if (NOT RESOLUTION IN_LIST SUPPORTED_RESOLUTIONS)
    set(SELECTED_RESOLUTION "")
    set(SELECTED_RESOLUTION_SCORE "")
    foreach(candidate_resolution IN LISTS SUPPORTED_RESOLUTIONS)
        string(REPLACE "_" ";" candidate_resolution_parts "${candidate_resolution}")
        list(GET candidate_resolution_parts 0 candidate_h_res)
        list(GET candidate_resolution_parts 1 candidate_v_res)

        if (
            (candidate_h_res LESS_EQUAL CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_H_RES) AND
            (candidate_v_res LESS_EQUAL CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_V_RES)
        )
            math(EXPR candidate_h_delta
                "${CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_H_RES} - ${candidate_h_res}"
            )
            math(EXPR candidate_v_delta
                "${CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_V_RES} - ${candidate_v_res}"
            )
            math(EXPR candidate_score "${candidate_h_delta} + ${candidate_v_delta}")

            if (SELECTED_RESOLUTION STREQUAL "")
                set(SELECTED_RESOLUTION "${candidate_resolution}")
                set(SELECTED_RESOLUTION_SCORE "${candidate_score}")
            elseif (candidate_score LESS SELECTED_RESOLUTION_SCORE)
                set(SELECTED_RESOLUTION "${candidate_resolution}")
                set(SELECTED_RESOLUTION_SCORE "${candidate_score}")
            endif()
        endif()
    endforeach()

    if (SELECTED_RESOLUTION STREQUAL "")
        message(
            WARNING
            "Unsupported asset resolution '${RESOLUTION}', using default '${DEFAULT_RESOLUTION}' "
            "(supported: ${SUPPORTED_RESOLUTIONS})"
        )
        set(RESOLUTION "${DEFAULT_RESOLUTION}")
    else()
        message(
            WARNING
            "Unsupported asset resolution '${RESOLUTION}', using nearest '${SELECTED_RESOLUTION}' "
            "(supported: ${SUPPORTED_RESOLUTIONS})"
        )
        set(RESOLUTION "${SELECTED_RESOLUTION}")
    endif()
endif()
message(STATUS "Asset Resolution: ${RESOLUTION}")
set(ASSETS_FILE "${CMAKE_BINARY_DIR}/${ASSETS_BIN_NAME}.bin")
build_speaker_assets_bin(${ASSETS_BIN_NAME} ${RESOLUTION} ${ASSETS_FILE} ${CONFIG_MMAP_FILE_NAME_LENGTH})
message(STATUS "Generated emote assets: ${ASSETS_FILE} -> ${ASSETS_PARTITION_NAME} partition")
esptool_py_flash_to_partition(flash ${ASSETS_PARTITION_NAME} "${ASSETS_FILE}")

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    ASSETS_PARTITION_NAME="${ASSETS_PARTITION_NAME}"
)

if(DEFINED ENV{IDF_CI_BUILD})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        IDF_CI_BUILD
    )
endif()

#
# The following WiFi credentials are used for CI test. Please ignore them if you are not running CI test.
#
if(DEFINED ENV{CI_TEST_WIFI_2_4G_AP1_SSID})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        CI_TEST_WIFI_2_4G_AP1_SSID="$ENV{CI_TEST_WIFI_2_4G_AP1_SSID}"
    )
endif()
if(DEFINED ENV{CI_TEST_WIFI_2_4G_AP1_PSW})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        CI_TEST_WIFI_2_4G_AP1_PSW="$ENV{CI_TEST_WIFI_2_4G_AP1_PSW}"
    )
endif()
