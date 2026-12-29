# Only the S31 mixer needs fast private PCM scratch space. Keep the managed
# component unchanged and compile a checked, build-local copy of its mixer.
function(vocat_audio_render_replace src_var before after)
    string(FIND "${${src_var}}" "${before}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Review VoCat mixer settings for this esp_audio_render version: ${before}")
    endif()
    string(REPLACE "${before}" "${after}" updated "${${src_var}}")
    set(${src_var} "${updated}" PARENT_SCOPE)
endfunction()

function(vocat_configure_mixer)
    idf_component_get_property(lib espressif__esp_audio_render COMPONENT_LIB)
    idf_component_get_property(dir espressif__esp_audio_render COMPONENT_DIR)
    set(original "${dir}/src/esp_audio_render.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${original}")
    file(READ "${original}" src)
    get_target_property(sources "${lib}" SOURCES)
    list(FILTER sources EXCLUDE REGEX "(^|/)esp_audio_render[.]c$")
    # 10 ms SRAM scratch blocks keep internal RAM lean while expanding each
    # PSRAM input ringbuffer to 160 ms (0 B extra SRAM), enforcing frame-aligned
    # atomic writes, and soft-ramping true underrun boundaries to eliminate pops.
    vocat_audio_render_replace(src
        "audio_render->cfg.process_period = AUDIO_RENDER_PERIOD"
        "audio_render->cfg.process_period = 10")
    vocat_audio_render_replace(src
        "audio_render->mixer_block_size * 6 / 2"
        "SAMPLE_SIZE_OF_PERIOD(160, audio_render->cfg.out_sample_info)")
    vocat_audio_render_replace(src
        "audio_render->task_cfg.stack_in_ext = true"
        "audio_render->task_cfg.stack_in_ext = false")
    vocat_audio_render_replace(src
        "audio_render_malloc_align(audio_render->mixer_block_size"
        "vocat_mixer_alloc(audio_render->mixer_block_size")
    vocat_audio_render_replace(src
        "static inline int write_rb(esp_gmf_rb_handle_t rb, uint8_t *data, uint32_t size)"
        "static inline __attribute__((unused)) int write_rb(esp_gmf_rb_handle_t rb, uint8_t *data, uint32_t size)")
    vocat_audio_render_replace(src
        "return write_rb(stream->rb, pcm_data, len);"
        "return vocat_mixer_write_rb(stream->rb, &stream->state, &stream->parent->running, pcm_data, len, stream->parent->mixer_block_size, SAMPLE_SIZE(stream->parent->cfg.out_sample_info));")
    vocat_audio_render_replace(src
        "return write_rb(stream->rb, pcm_data, pcm_size);"
        "return vocat_mixer_write_rb(stream->rb, &stream->state, &stream->parent->running, pcm_data, pcm_size, audio_render->mixer_block_size, SAMPLE_SIZE(audio_render->cfg.out_sample_info));")
    vocat_audio_render_replace(src
        "bool consume_fast = false;"
        "bool consume_fast = false;\n    bool fade_in_needed[actual_stream];\n    memset(fade_in_needed, 0, sizeof(fade_in_needed));")
    vocat_audio_render_replace(src
        "bool had_valid_data = false;"
        "bool had_valid_data = false;\n        bool waited_this_cycle = false;")
    vocat_audio_render_replace(src
        "clear_mixer_in(audio_render, stream);\n                continue;"
        "fade_in_needed[i] = false;\n                clear_mixer_in(audio_render, stream);\n                continue;")
    vocat_audio_render_replace(src
        "            esp_gmf_data_bus_block_t blk = {\n                .buf = stream->mixed_in_buf,\n                .buf_length = audio_render->mixer_block_size,\n            };\n            uint32_t available = 0;\n            esp_gmf_rb_bytes_filled(rb, &available);\n            if (consume_fast && available < audio_render->mixer_block_size) {\n                // Use block read for first not enough stream when post consume too fast\n                esp_gmf_rb_acquire_read(rb, &blk, audio_render->mixer_block_size,\n                                        AUDIO_RENDER_TIME_TO_TICKS(audio_render->cfg.process_period));\n                esp_gmf_rb_release_read(rb, &blk, 0);\n                consume_fast = false;\n            } else if (available > 0) {\n                uint32_t to_read = available > audio_render->mixer_block_size ? audio_render->mixer_block_size : available;\n                esp_gmf_rb_acquire_read(rb, &blk, to_read, 0);\n                esp_gmf_rb_release_read(rb, &blk, 0);\n            }\n            if (blk.valid_size > 0) {\n                // Set left data to be 0\n                if (blk.valid_size < audio_render->mixer_block_size) {\n                    memset(stream->mixed_in_buf + blk.valid_size, 0, audio_render->mixer_block_size - blk.valid_size);\n                }\n                had_valid_data = true;\n                stream->mixer_empty = false;\n            } else {\n                clear_mixer_in(audio_render, stream);\n            }"
        "            if (vocat_mixer_read_stream(rb, stream->mixed_in_buf, audio_render->mixer_block_size,\n                                        audio_render->cfg.process_period,\n                                        audio_render->cfg.out_sample_info.bits_per_sample,\n                                        audio_render->cfg.out_sample_info.channel,\n                                        &consume_fast, &waited_this_cycle,\n                                        &stream->mixer_empty, &fade_in_needed[i])) {\n                had_valid_data = true;\n            }")
    set(local "${CMAKE_CURRENT_BINARY_DIR}/vocat_audio_render.c")
    file(CONFIGURE OUTPUT "${local}" CONTENT
        "#include \"${CMAKE_CURRENT_SOURCE_DIR}/main/private/vocat_mixer.h\"\n@src@" @ONLY)
    set_property(TARGET "${lib}" PROPERTY SOURCES ${sources} "${local}")
endfunction()
vocat_configure_mixer()
