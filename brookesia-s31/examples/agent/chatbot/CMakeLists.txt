# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly

# Force Ninja to use response files to completely solve the 32KB Windows command line length limit
if("${CMAKE_GENERATOR}" MATCHES "Ninja")
    set(CMAKE_NINJA_FORCE_RESPONSE_FILE 1 CACHE INTERNAL "")
endif()

cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Work around esp-idf-configdep mapping CONFIG_ESP_LVGL_ADAPTER_PARTIAL_AUX_IMG_CACHE
# to a Windows-invalid path containing the reserved device name "aux".
# Only force this off on Windows: elsewhere it makes idf.py's default
# `-DCONFIGDEP_ENABLE=True` permanently disagree with the forced cache value, which
# makes idf.py re-run CMake configure on every build/flash (~24s each time).
if(CMAKE_HOST_WIN32)
    set(CONFIGDEP_ENABLE 0 CACHE BOOL "Disable esp-idf-configdep for Windows AUX path compatibility" FORCE)
endif()

set(PROJECT_VER "4.3.3")
project(example_agent_chatbot)

# LVGL's QR encoder exports the same symbols used by the Emote QR wrapper.
# Keep the LVGL copy because its widget also needs the version-size helpers.
if(CONFIG_LV_USE_QRCODE)
    idf_component_get_property(emote_gfx_lib espressif2022__esp_emote_gfx COMPONENT_LIB)
    get_target_property(emote_gfx_sources "${emote_gfx_lib}" SOURCES)
    list(FILTER emote_gfx_sources EXCLUDE REGEX "/qrcodegen[.]c$")
    set_property(TARGET "${emote_gfx_lib}" PROPERTY SOURCES "${emote_gfx_sources}")
endif()

# Temporary workaround for `espressif__mcp-c-sdk` stringop-truncation warning
idf_build_set_property(COMPILE_OPTIONS -Wno-error=stringop-truncation APPEND)

# The idle watchdog can inspect its task list while external memory is unavailable.
# Keep the IDF allocation override scoped to task_wdt.c on this PSRAM target.
if(CONFIG_IDF_TARGET_ESP32S31 AND CONFIG_SPIRAM_USE_MALLOC AND CONFIG_ESP_TASK_WDT_EN)
    idf_component_get_property(esp_system_lib esp_system COMPONENT_LIB)
    idf_component_get_property(esp_system_dir esp_system COMPONENT_DIR)
    set_property(SOURCE "${esp_system_dir}/task_wdt/task_wdt.c"
        TARGET_DIRECTORY ${esp_system_lib} APPEND PROPERTY COMPILE_OPTIONS
        "-include" "${CMAKE_CURRENT_LIST_DIR}/main/private/task_wdt_internal_alloc.h")
endif()

if(CONFIG_IDF_TARGET_ESP32S31 AND CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM)
    idf_component_get_property(websocket_lib espressif__esp_websocket_client COMPONENT_LIB)
    idf_component_get_property(websocket_dir espressif__esp_websocket_client COMPONENT_DIR)
    set_property(SOURCE "${websocket_dir}/esp_websocket_client.c"
        TARGET_DIRECTORY ${websocket_lib} APPEND PROPERTY COMPILE_OPTIONS
        "-include" "${CMAKE_CURRENT_LIST_DIR}/main/private/intercom_websocket_stack.h")
    idf_component_get_property(main_lib main COMPONENT_LIB)
    target_compile_definitions(${main_lib} PRIVATE VOCAT_INTERCOM_WEBSOCKET_PSRAM=1)
endif()

brookesia_compile_tuning_apply_current_project()

if(CONFIG_ESP_BOARD_ESP32_S31_VOCAT)
    include(cmake/vocat_audio_render.cmake)
    if(CONFIG_SPIRAM_USE_MALLOC)
        idf_component_get_property(pthread_lib pthread COMPONENT_LIB)
        idf_component_get_property(pthread_dir pthread COMPONENT_DIR)
        set_property(SOURCE "${pthread_dir}/pthread_local_storage.c"
            TARGET_DIRECTORY ${pthread_lib} APPEND PROPERTY COMPILE_OPTIONS
            "-include" "${CMAKE_CURRENT_LIST_DIR}/main/private/pthread_tls_internal_alloc.h")
    endif()

    idf_component_get_property(gmf_io_lib espressif__gmf_io COMPONENT_LIB)
    idf_component_get_property(gmf_io_dir espressif__gmf_io COMPONENT_DIR)
    set_property(SOURCE "${gmf_io_dir}/esp_gmf_io_file.c"
        TARGET_DIRECTORY ${gmf_io_lib} APPEND PROPERTY COMPILE_OPTIONS
        "-include" "${CMAKE_CURRENT_LIST_DIR}/main/private/sd_audio_file.h")

    if(CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM)
        idf_build_get_property(_vocat_build_comps BUILD_COMPONENTS)
        foreach(_lvgl_comp IN ITEMS lvgl__lvgl lvgl)
            if(_lvgl_comp IN_LIST _vocat_build_comps)
                idf_component_get_property(_lvgl_lib ${_lvgl_comp} COMPONENT_LIB)
                idf_component_get_property(_lvgl_dir ${_lvgl_comp} COMPONENT_DIR)
                if(EXISTS "${_lvgl_dir}/src/osal/lv_freertos.c")
                    set_property(SOURCE "${_lvgl_dir}/src/osal/lv_freertos.c"
                        TARGET_DIRECTORY ${_lvgl_lib} APPEND PROPERTY COMPILE_OPTIONS
                        "-include" "${CMAKE_CURRENT_LIST_DIR}/main/private/lvgl_draw_task_psram.h")
                endif()
            endif()
        endforeach()
    endif()

    idf_build_get_property(_vocat_build_comps BUILD_COMPONENTS)
    foreach(_os_comp IN ITEMS
        brookesia_service_manager brookesia_service_storage brookesia_service_sntp
        brookesia_service_wifi brookesia_service_device brookesia_service_display
        brookesia_agent_manager brookesia_agent_xiaozhi brookesia_agent_coze brookesia_agent_openai
        brookesia_lib_utils brookesia_service_bt_speaker brookesia_service_audio
        esp_http_client esp_http_server esp-tls esp_https_ota app_update
        nvs_flash console vfs esp_netif
        espressif__esp_board_manager esp_board_manager
        espressif__mcp-c-sdk espressif__esp_xiaozhi espressif__esp_coze
        espressif__esp_websocket_client espressif__cjson)
        if(_os_comp IN_LIST _vocat_build_comps)
            idf_component_get_property(_os_lib ${_os_comp} COMPONENT_LIB)
            target_compile_options(${_os_lib} PRIVATE -Os)
        endif()
    endforeach()

    foreach(_bmgr_comp IN ITEMS espressif__esp_board_manager esp_board_manager)
        if(_bmgr_comp IN_LIST _vocat_build_comps)
            idf_component_get_property(_bmgr_lib ${_bmgr_comp} COMPONENT_LIB)
            idf_component_get_property(_bmgr_dir ${_bmgr_comp} COMPONENT_DIR)
            if(EXISTS "${_bmgr_dir}/peripherals/periph_i2s/periph_i2s.c")
                set_property(SOURCE "${_bmgr_dir}/peripherals/periph_i2s/periph_i2s.c"
                    TARGET_DIRECTORY ${_bmgr_lib} APPEND PROPERTY COMPILE_OPTIONS
                    "-include" "${CMAKE_CURRENT_LIST_DIR}/main/private/i2s_dma_compact.h")
            endif()
        endif()
    endforeach()
endif()
