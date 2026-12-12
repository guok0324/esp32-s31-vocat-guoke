# Only the S31 mixer needs fast private PCM scratch space. Keep the managed
# component unchanged and compile a checked, build-local copy of its mixer.
function(vocat_configure_mixer)
    idf_component_get_property(lib espressif__esp_audio_render COMPONENT_LIB)
    idf_component_get_property(dir espressif__esp_audio_render COMPONENT_DIR)
    set(original "${dir}/src/esp_audio_render.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${original}")
    file(READ "${original}" src)
    get_target_property(sources "${lib}" SOURCES)
    list(FILTER sources EXCLUDE REGEX "(^|/)esp_audio_render[.]c$")
    # 10 ms scratch blocks halve internal memory usage, retain 60 ms of
    # queued PCM per input in PSRAM and keep the existing I/O timeout.
    foreach(change IN ITEMS
            "audio_render->cfg.process_period = AUDIO_RENDER_PERIOD@audio_render->cfg.process_period = 10"
            "audio_render->mixer_block_size * 6 / 2@SAMPLE_SIZE_OF_PERIOD(60, audio_render->cfg.out_sample_info)"
            "audio_render->task_cfg.stack_in_ext = true@audio_render->task_cfg.stack_in_ext = false"
            "audio_render_malloc_align(audio_render->mixer_block_size@vocat_mixer_alloc(audio_render->mixer_block_size")
        string(REPLACE "@" ";" pair "${change}")
        list(GET pair 0 before)
        list(GET pair 1 after)
        string(FIND "${src}" "${before}" found)
        if(found EQUAL -1)
            message(FATAL_ERROR "Review VoCat mixer settings for this esp_audio_render version: ${before}")
        endif()
        string(REPLACE "${before}" "${after}" src "${src}")
    endforeach()
    set(local "${CMAKE_CURRENT_BINARY_DIR}/vocat_audio_render.c")
    file(CONFIGURE OUTPUT "${local}" CONTENT
        "#include \"${CMAKE_CURRENT_SOURCE_DIR}/main/private/vocat_mixer.h\"\n@src@" @ONLY)
    set_property(TARGET "${lib}" PROPERTY SOURCES ${sources} "${local}")
endfunction()
vocat_configure_mixer()
