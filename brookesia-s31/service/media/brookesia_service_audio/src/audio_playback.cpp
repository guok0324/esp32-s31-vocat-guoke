/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "private/audio_impl.hpp"

#include <algorithm>
#include <cstdio>
#include <sys/stat.h>

extern "C" uint32_t esp_asp_http_buffer_get_wait_ms() __attribute__((weak));

extern "C" bool vocat_music_stop_due() __attribute__((weak));

namespace esp_brookesia::service {

static uint32_t http_wait_ms(const std::string &url)
{
    if (esp_asp_http_buffer_get_wait_ms &&
            (url.starts_with("http://") || url.starts_with("https://"))) {
        return esp_asp_http_buffer_get_wait_ms();
    }
    return 0;
}

std::string AudioPlayback::get_component_version()
{
    return make_version(
               BROOKESIA_SERVICE_AUDIO_VER_MAJOR, BROOKESIA_SERVICE_AUDIO_VER_MINOR, BROOKESIA_SERVICE_AUDIO_VER_PATCH
           );
}


bool AudioPlayback::on_init()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGI(
        "Version: %1%.%2%.%3%", BROOKESIA_SERVICE_AUDIO_VER_MAJOR, BROOKESIA_SERVICE_AUDIO_VER_MINOR,
        BROOKESIA_SERVICE_AUDIO_VER_PATCH
    );

    return true;
}


bool AudioPlayback::on_start()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    initialize_control_default_state();

    auto playback_handle = hal::acquire_interface<hal::audio::PlaybackIface>(
                               hal::audio::PlaybackIface::get_default_instance_name()
                           );
    auto playback_iface = playback_handle.get();
    BROOKESIA_CHECK_NULL_RETURN(playback_iface, false, "Failed to get audio playback interface");
    BROOKESIA_CHECK_FALSE_RETURN(
    playback_iface->open([this](AudioPlayState state) {
        on_playback_event(state);
    }),
    false, "Failed to open audio playback"
    );

    play_state_ = AudioPlayState::Idle;
    playback_url_.clear();
    item_elapsed_ms_ = 0;
    item_playing_since_ms_ = 0;
    pause_requested_ = false;
    clear_pending_interrupt_playback();
    playback_iface_ = std::move(playback_handle);
#if BROOKESIA_SERVICE_AUDIO_PLAYBACK_ENABLE_AUTO_LOAD_DATA
    load_control_data_from_storage();
#endif

    return true;
}


void AudioPlayback::on_stop()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    std::queue<PlaybackRequest>().swap(playback_queue_);
    is_processing_queue_ = false;
    pause_requested_ = false;
    clear_pending_interrupt_playback();
    cancel_playlist_scheduled_task();
    flush_volume_save();

    if (playback_iface_) {
        playback_iface_->close();
    }
    playback_iface_.reset();
    player_iface_.reset();
    control_data_loaded_ = false;
}


std::expected<void, std::string> AudioPlayback::function_play(
    const std::string &url, const boost::json::object &config
)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: url(%1%), config(%2%)", url, BROOKESIA_DESCRIBE_TO_STR(config));

    AudioPlayUrlConfig playback_config = {};
    if (!BROOKESIA_DESCRIBE_FROM_JSON(config, playback_config)) {
        return std::unexpected("Invalid play URL config");
    }

    return submit_playback_request(PlaybackRequest{
        .urls = {url},
        .config = playback_config,
    });
}


std::expected<void, std::string> AudioPlayback::function_play_list(
    const boost::json::array &urls, const boost::json::object &config
)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    BROOKESIA_LOGD("Params: urls(%1%), config(%2%)", urls.size(), BROOKESIA_DESCRIBE_TO_STR(config));

    if (urls.empty()) {
        return std::unexpected("URLs array is empty");
    }

    std::vector<std::string> url_list;
    url_list.reserve(urls.size());
    for (const auto &url_value : urls) {
        if (!url_value.is_string()) {
            return std::unexpected("Invalid URL in array: expected string");
        }
        url_list.push_back(std::string(url_value.as_string()));
    }

    AudioPlayUrlConfig playback_config = {};
    if (!BROOKESIA_DESCRIBE_FROM_JSON(config, playback_config)) {
        return std::unexpected("Invalid play URL config");
    }

    return submit_playback_request(PlaybackRequest{
        .urls = std::move(url_list),
        .config = playback_config,
    });
}


std::expected<void, std::string> AudioPlayback::submit_playback_request(PlaybackRequest request)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (helper::playback_focus.held()) return std::unexpected("Audio output is reserved");
    if (request.config.only_if_idle) {
        if (request.config.interrupt) {
            return std::unexpected("Only-if-idle playback cannot interrupt");
        }
        if ((play_state_ != AudioPlayState::Idle) || (playlist_state_.phase != PlaylistPhase::Inactive) ||
                !playback_queue_.empty() || is_processing_queue_ || pause_requested_ || stop_for_pending_interrupt_ ||
                pending_interrupt_request_.has_value()) {
            return std::unexpected("Audio playback is busy");
        }
    }

    if (request.config.interrupt) {
        return submit_interrupt_playback_request(std::move(request));
    }

    playback_queue_.push(std::move(request));
    is_processing_queue_ = true;
    BROOKESIA_LOGD("Queued playback request, queue size: %1%", playback_queue_.size());

    if ((play_state_ == AudioPlayState::Idle) && (playlist_state_.phase == PlaylistPhase::Inactive)) {
        process_playback_queue();
    }

    return {};
}


std::expected<void, std::string> AudioPlayback::submit_interrupt_playback_request(PlaybackRequest request)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    bool should_stop_paused_playback = (play_state_ == AudioPlayState::Paused) || pause_requested_;
    bool allow_gap_idle_before_start = (play_state_ != AudioPlayState::Idle) && (request.config.delay_ms > 0);

    std::queue<PlaybackRequest>().swap(playback_queue_);
    is_processing_queue_ = false;
    clear_pending_interrupt_playback();
    cancel_playlist_scheduled_task();

    if (should_stop_paused_playback) {
        pending_interrupt_request_ = std::move(request);
        stop_for_pending_interrupt_ = true;
        pause_requested_ = false;

        if (!playback_iface_ || !playback_iface_->stop()) {
            clear_pending_interrupt_playback();
            return std::unexpected("Failed to stop paused playback before interrupt");
        }
        return {};
    }

    auto config = request.config;
    start_playlist(std::move(request.urls), config, allow_gap_idle_before_start);

    return {};
}


// Serialized with Play, Stop, Seek, UI commands and HAL state notifications.
// Never identify a playback by its URL: the same song may have been reselected.
std::expected<void, std::string> AudioPlayback::sync_playback_focus()
{
    auto &focus = helper::playback_focus;
    const auto session = playlist_state_.session_id;
    if (focus.held() && play_state_ == AudioPlayState::Playing && !pause_requested_ &&
            !stop_for_pending_interrupt_ && playlist_state_.phase == PlaylistPhase::PlayingCurrentItem) {
        const auto intent = focus.intent();
        if (auto result = function_pause(); !result) return result;
        focus_ticket_.remember(session, intent);
        BROOKESIA_LOGI("Focus paused session %1%, mask=%2%", session, focus.mask());
    }
    if (applied_output_ != focus.output_volume(desired_mute_ ? 0 : desired_volume_) &&
            !apply_control_state_to_hal()) return std::unexpected("Audio gain unavailable");
    if (focus.held()) return {};
    if (!focus_ticket_.active()) return {};
    if (!focus_ticket_.matches(session, focus) || (vocat_music_stop_due && vocat_music_stop_due())) {
        focus_ticket_.clear();
        if (focus_deferred_) cancel_playlist_scheduled_task();
        return {};
    }
    if (focus.held()) return {};
    if (focus_deferred_) {
        focus_ticket_.clear();
        focus_deferred_ = false;
        play_playlist_url_at_index(playlist_state_.current_url_index);
        return {};
    }
    // A short owner can end before the HAL has acknowledged Pause. The
    // Paused event below will retry, without resuming a subsequent manual pause.
    if (play_state_ != AudioPlayState::Paused || pause_requested_) return {};
    auto result = function_resume();
    if (result) BROOKESIA_LOGI("Focus resumed session %1%", session);
    return result;
}

std::expected<void, std::string> AudioPlayback::function_pause()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    focus_ticket_.clear();
    if (focus_deferred_) {
        cancel_playlist_scheduled_task();
        return {};
    }
    if (play_state_ == AudioPlayState::Paused || pause_requested_) return {};
    pause_requested_ = true;
    const bool pause_ok = playback_iface_ && playback_iface_->pause();
    if (!pause_ok) {
        pause_requested_ = false;
        return std::unexpected("Failed to pause playback");
    }
    suspend_playlist_scheduled_task();

    return {};
}


std::expected<void, std::string> AudioPlayback::function_resume()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (helper::playback_focus.held()) return std::unexpected("Audio output is reserved");
    pause_requested_ = false;
    if (!playback_iface_ || !playback_iface_->resume()) {
        return std::unexpected("Failed to resume playback");
    }
    if (!stop_for_pending_interrupt_) {
        pending_interrupt_request_.reset();
    }
    focus_ticket_.clear();
    resume_playlist_scheduled_task();

    return {};
}


std::expected<void, std::string> AudioPlayback::function_stop()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    pause_requested_ = false;
    clear_pending_interrupt_playback();
    cancel_playlist_scheduled_task();
    if (!playback_iface_ || !playback_iface_->stop()) {
        return std::unexpected("Failed to stop playback");
    }

    return {};
}

std::expected<void, std::string> AudioPlayback::function_seek(double position_ms, double duration_ms)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!playback_iface_) {
        return std::unexpected("Playback interface is not available");
    }
    if (helper::playback_focus.held()) return std::unexpected("Audio output is reserved");
    if (play_state_ != AudioPlayState::Playing && play_state_ != AudioPlayState::Paused) {
        return std::unexpected("Playback is not active");
    }
    if (playback_url_.starts_with("http://") || playback_url_.starts_with("https://")) {
        return std::unexpected("Online audio is not seekable");
    }
    if (!(duration_ms > 0.0) || position_ms < 0.0) {
        return std::unexpected("Invalid seek parameters");
    }

    const uint64_t dur_ms = static_cast<uint64_t>(duration_ms);
    const uint64_t target_ms = std::min<uint64_t>(static_cast<uint64_t>(position_ms), dur_ms);

    uint64_t total_size = playback_iface_->get_stream_size();
    uint64_t data_offset = 0;

    if (playback_url_.starts_with("file://")) {
        std::string path = playback_url_.substr(7);
        if (!path.starts_with('/')) {
            path.insert(path.begin(), '/');
        }
        if (total_size == 0) {
            struct stat st{};
            if (stat(path.c_str(), &st) == 0 && st.st_size > 0) {
                total_size = static_cast<uint64_t>(st.st_size);
            }
        }
        /* Skip ID3v2 tag header (which may include large embedded album art) so
         * proportional byte seeking maps closely to actual audio duration. */
        FILE *f = std::fopen(path.c_str(), "rb");
        if (f != nullptr) {
            uint8_t hdr[10]{};
            if (std::fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
                hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
                const uint32_t tag_sz =
                    ((static_cast<uint32_t>(hdr[6] & 0x7F) << 21) |
                     (static_cast<uint32_t>(hdr[7] & 0x7F) << 14) |
                     (static_cast<uint32_t>(hdr[8] & 0x7F) << 7)  |
                     static_cast<uint32_t>(hdr[9] & 0x7F));
                const uint64_t offset = static_cast<uint64_t>(tag_sz) + 10ULL;
                if (total_size > 0 && offset < total_size / 2ULL) {
                    data_offset = offset;
                }
            }
            std::fclose(f);
        }
    }

    if (total_size == 0) {
        return std::unexpected("Stream size unavailable for seeking");
    }

    const uint64_t audio_bytes = (total_size > data_offset) ? (total_size - data_offset) : total_size;
    uint64_t byte_pos = data_offset + (audio_bytes * target_ms) / dur_ms;
    if (byte_pos + 1024ULL >= total_size && total_size > 1024ULL) {
        byte_pos = total_size - 1024ULL;
    }

    seeking_ = true;
    const bool ok = playback_iface_->seek(byte_pos);
    seeking_ = false;
    if (!ok) {
        return std::unexpected("Failed to seek playback stream");
    }

    item_elapsed_ms_ = static_cast<int64_t>(target_ms);
    if (play_state_ == AudioPlayState::Playing) {
        item_playing_since_ms_ = get_current_time_ms();
        http_wait_at_play_ms_ = http_wait_ms(playback_url_);
    }
    BROOKESIA_LOGI("Seeked '%1%' to %2%/%3% ms (byte %4%/%5%)",
                   playback_url_, target_ms, dur_ms, byte_pos, total_size);
    return {};
}


int64_t AudioPlayback::playback_elapsed_at(int64_t now_ms) const
{
    if (item_playing_since_ms_ == 0) return item_elapsed_ms_;
    const uint32_t stalled_ms = http_wait_ms(playback_url_) - http_wait_at_play_ms_;
    return item_elapsed_ms_ + std::max<int64_t>(0, now_ms - item_playing_since_ms_ - stalled_ms);
}

std::expected<boost::json::object, std::string> AudioPlayback::function_get_playback_status()
{
    const auto elapsed_ms = playback_elapsed_at(get_current_time_ms());
    const int64_t stream_bytes = playback_iface_ ? static_cast<int64_t>(playback_iface_->get_stream_size()) : 0;
    return boost::json::object{
        {"url", playback_url_},
        {"state", playlist_state_.phase == PlaylistPhase::StartingItem ?
            "Starting" : BROOKESIA_DESCRIBE_TO_STR(play_state_)},
        {"elapsed_ms", elapsed_ms},
        {"stream_bytes", stream_bytes},
    };
}

void AudioPlayback::start_playlist(
    std::vector<std::string> urls, const AudioPlayUrlConfig &config, bool allow_gap_idle_before_start
)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    uint32_t total_loops = (config.loop_count == 0) ? 1 : config.loop_count;
    uint32_t new_session_id = 0;

    focus_ticket_.clear();
    focus_deferred_ = false;
    playlist_state_.urls = std::move(urls);
    playlist_state_.config = config;
    playlist_state_.current_url_index = 0;
    playlist_state_.current_loop = 0;
    playlist_state_.total_loops = total_loops;
    playlist_state_.phase = PlaylistPhase::WaitingToStart;
    playlist_state_.allow_gap_idle_before_start = allow_gap_idle_before_start;
    playlist_state_.gap_idle_published_before_start = false;
    playlist_state_.scheduled_task_id = 0;
    playlist_state_.pause_start_ms = 0;
    playlist_state_.paused_duration_ms = 0;
    playlist_state_.start_time_ms = 0;
    new_session_id = ++playlist_session_counter_;
    playlist_state_.session_id = new_session_id;

    BROOKESIA_LOGD("Starting playlist: %1% URLs x %2% loops, session %3%", urls.size(), total_loops, new_session_id);

    play_playlist_url_at_index(0);
}


void AudioPlayback::clear_pending_interrupt_playback()
{
    pending_interrupt_request_.reset();
    stop_for_pending_interrupt_ = false;
}


void AudioPlayback::start_pending_interrupt_playback_after_idle()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (!pending_interrupt_request_) {
        clear_pending_interrupt_playback();
        return;
    }

    auto request = std::move(*pending_interrupt_request_);
    clear_pending_interrupt_playback();

    if (request.config.delay_ms > 0) {
        auto result = publish_event(BROOKESIA_DESCRIBE_TO_STR(Helper::EventId::PlayStateChanged), {
            BROOKESIA_DESCRIBE_TO_STR(AudioPlayState::Idle)
        });
        BROOKESIA_CHECK_FALSE_EXECUTE(result, {}, {
            BROOKESIA_LOGE("Failed to publish play state changed event");
        });
    }

    auto config = request.config;
    start_playlist(std::move(request.urls), config, false);
}


void AudioPlayback::play_playlist_url_at_index(size_t index)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    std::string url;
    uint32_t delay_ms = 0;
    uint32_t session_id = 0;
    uint32_t current_loop = 0;
    uint32_t total_loops = 0;

    if (index >= playlist_state_.urls.size()) {
        return;
    }
    url = playlist_state_.urls[index];
    session_id = playlist_state_.session_id;
    current_loop = playlist_state_.current_loop;
    total_loops = playlist_state_.total_loops;

    if (index == 0) {
        delay_ms = (current_loop == 0) ? playlist_state_.config.delay_ms : playlist_state_.config.loop_interval_ms;
    }

    size_t url_count = playlist_state_.urls.size();
    auto do_play = [this, url, session_id, index, current_loop, total_loops, url_count]() {
        if (playlist_state_.session_id != session_id || playlist_state_.phase != PlaylistPhase::WaitingToStart) {
            BROOKESIA_LOGD(
                "Playlist playback cancelled (session %1% vs current %2%)", session_id, playlist_state_.session_id
            );
            return;
        }
        if (helper::playback_focus.held()) {
            // An already accepted request raced a new owner. Start only when released.
            playlist_state_.scheduled_task_id = 0;
            focus_deferred_ = true;
            focus_ticket_.remember(session_id, helper::playback_focus.intent());
            return;
        }
        if (index == 0 && current_loop == 0) {
            playlist_state_.start_time_ms = get_current_time_ms();
        }
        playlist_state_.scheduled_task_id = 0;
        playlist_state_.phase = PlaylistPhase::StartingItem;
        playback_url_ = url;
        item_elapsed_ms_ = 0;
        item_playing_since_ms_ = 0;

        BROOKESIA_LOGI(
            "Playing [loop %1%/%2%, url %3%/%4%]: %5%", current_loop + 1, total_loops, index + 1, url_count, url
        );

        if (!playback_iface_ || !playback_iface_->play(url)) {
            BROOKESIA_LOGE("Failed to play URL: %1%", url);
            playlist_state_.phase = PlaylistPhase::Inactive;
            playlist_state_.allow_gap_idle_before_start = false;
            playlist_state_.gap_idle_published_before_start = false;
            if (play_state_ == AudioPlayState::Idle) {
                // A rejected start may never produce a HAL state event.
                if (!publish_event(BROOKESIA_DESCRIBE_TO_STR(Helper::EventId::PlayStateChanged), {
                    BROOKESIA_DESCRIBE_TO_STR(AudioPlayState::Idle)
                })) {
                    BROOKESIA_LOGE("Failed to publish play state after URL start error");
                }
                if (is_processing_queue_) {
                    process_playback_queue();
                }
            }
        }
    };

    auto scheduler = get_task_scheduler();
    if (scheduler) {
        lib_utils::TaskScheduler::TaskId task_id = 0;
        if (delay_ms > 0) {
            BROOKESIA_LOGD("Scheduling playback after %1% ms delay", delay_ms);
            scheduler->post_delayed(std::move(do_play), delay_ms, &task_id, get_call_task_group());
        } else {
            scheduler->post(std::move(do_play), &task_id, get_call_task_group());
        }
        if (playlist_state_.session_id == session_id) {
            playlist_state_.scheduled_task_id = task_id;
        }
    } else {
        BROOKESIA_LOGW("TaskScheduler not available, executing directly");
        do_play();
    }
}


void AudioPlayback::advance_playlist()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    bool play_next_url = false;
    bool start_next_loop = false;
    bool playlist_finished = false;
    size_t next_url_index = 0;

    if (playlist_state_.phase != PlaylistPhase::PlayingCurrentItem) {
        return;
    }

    playlist_state_.current_url_index++;
    if (playlist_state_.current_url_index < playlist_state_.urls.size()) {
        play_next_url = true;
        next_url_index = playlist_state_.current_url_index;
    } else {
        playlist_state_.current_loop++;
        if (playlist_state_.config.timeout_ms > 0) {
            int64_t total_elapsed = get_current_time_ms() - playlist_state_.start_time_ms;
            int64_t effective_elapsed = total_elapsed - playlist_state_.paused_duration_ms;
            if (effective_elapsed >= static_cast<int64_t>(playlist_state_.config.timeout_ms)) {
                BROOKESIA_LOGI("Playlist timeout after %1% ms (effective)", effective_elapsed);
                playlist_state_.phase = PlaylistPhase::Inactive;
                playlist_finished = true;
            }
        }

        if (!playlist_finished) {
            bool more_loops = (playlist_state_.total_loops == UINT32_MAX) ||
                              (playlist_state_.current_loop < playlist_state_.total_loops);
            if (more_loops) {
                playlist_state_.current_url_index = 0;
                start_next_loop = true;
            } else {
                playlist_state_.phase = PlaylistPhase::Inactive;
                playlist_finished = true;
            }
        }
    }

    if (play_next_url) {
        playlist_state_.phase = PlaylistPhase::WaitingToStart;
        playlist_state_.allow_gap_idle_before_start = false;
        playlist_state_.gap_idle_published_before_start = false;
        play_playlist_url_at_index(next_url_index);
    } else if (start_next_loop) {
        auto idle_result = publish_event(BROOKESIA_DESCRIBE_TO_STR(Helper::EventId::PlayStateChanged), {
            BROOKESIA_DESCRIBE_TO_STR(AudioPlayState::Idle)
        });
        BROOKESIA_CHECK_FALSE_EXECUTE(idle_result, {}, {
            BROOKESIA_LOGE("Failed to publish play state changed event");
        });
        playlist_state_.phase = PlaylistPhase::WaitingToStart;
        playlist_state_.allow_gap_idle_before_start = false;
        playlist_state_.gap_idle_published_before_start = false;
        play_playlist_url_at_index(0);
    } else if (playlist_finished) {
        auto result = publish_event(BROOKESIA_DESCRIBE_TO_STR(Helper::EventId::PlayStateChanged), {
            BROOKESIA_DESCRIBE_TO_STR(AudioPlayState::Idle)
        });
        BROOKESIA_CHECK_FALSE_EXECUTE(result, {}, {
            BROOKESIA_LOGE("Failed to publish play state changed event");
        });

        if (is_processing_queue_) {
            process_playback_queue();
        }
    }
}


void AudioPlayback::cancel_playlist_scheduled_task()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    lib_utils::TaskScheduler::TaskId task_id = playlist_state_.scheduled_task_id;
    focus_ticket_.clear();
    focus_deferred_ = false;
    playlist_state_.scheduled_task_id = 0;
    playlist_state_.phase = PlaylistPhase::Inactive;
    playlist_state_.allow_gap_idle_before_start = false;
    playlist_state_.gap_idle_published_before_start = false;

    if (task_id != 0) {
        auto scheduler = get_task_scheduler();
        if (scheduler) {
            scheduler->cancel(task_id);
        }
    }
}


void AudioPlayback::suspend_playlist_scheduled_task()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    lib_utils::TaskScheduler::TaskId task_id = playlist_state_.scheduled_task_id;
    if ((playlist_state_.phase != PlaylistPhase::Inactive) && (playlist_state_.pause_start_ms == 0)) {
        playlist_state_.pause_start_ms = get_current_time_ms();
    }

    if (task_id != 0) {
        auto scheduler = get_task_scheduler();
        if (scheduler) {
            scheduler->suspend(task_id);
        }
    }
}


void AudioPlayback::resume_playlist_scheduled_task()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    lib_utils::TaskScheduler::TaskId task_id = playlist_state_.scheduled_task_id;
    if ((playlist_state_.phase != PlaylistPhase::Inactive) && (playlist_state_.pause_start_ms != 0)) {
        int64_t current_time_ms = get_current_time_ms();
        playlist_state_.paused_duration_ms += current_time_ms - playlist_state_.pause_start_ms;
        playlist_state_.pause_start_ms = 0;
    }

    if (task_id != 0) {
        auto scheduler = get_task_scheduler();
        if (scheduler) {
            scheduler->resume(task_id);
        }
    }
}


void AudioPlayback::process_playback_queue()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    if (playlist_state_.phase != PlaylistPhase::Inactive) {
        return;
    }

    if (playback_queue_.empty()) {
        is_processing_queue_ = false;
        return;
    }

    auto request = std::move(playback_queue_.front());
    playback_queue_.pop();
    is_processing_queue_ = true;
    start_playlist(std::move(request.urls), request.config, false);
}


void AudioPlayback::on_playback_event(AudioPlayState event)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    auto task_func = [this, event]() {
        if (seeking_ && (event == AudioPlayState::Paused || event == AudioPlayState::Playing)) {
            return;
        }
        const bool playback_failed = event == AudioPlayState::Error;
        const auto new_state = playback_failed ? AudioPlayState::Idle : event;
        const bool starting = new_state == AudioPlayState::Playing &&
                              (playlist_state_.phase == PlaylistPhase::WaitingToStart ||
                               playlist_state_.phase == PlaylistPhase::StartingItem);
        const bool startup_failed = new_state == AudioPlayState::Idle &&
                                    playlist_state_.phase == PlaylistPhase::StartingItem &&
                                    !stop_for_pending_interrupt_;
        const bool pending_interrupt = new_state == AudioPlayState::Idle &&
                                       stop_for_pending_interrupt_ && pending_interrupt_request_.has_value();
        if (new_state == play_state_ && !starting && !pending_interrupt && !playback_failed && !startup_failed) {
            return;
        }
        // GMF can fail before Playing, or while an HTTP stream is already active.
        if (playback_failed || startup_failed) {
            cancel_playlist_scheduled_task();
        }
        const PlaylistPhase playlist_phase = playlist_state_.phase;
        bool is_first_url_of_loop = (playlist_state_.current_url_index == 0);

        const int64_t now_ms = get_current_time_ms();
        if (new_state == AudioPlayState::Playing) {
            item_playing_since_ms_ = now_ms;
            http_wait_at_play_ms_ = http_wait_ms(playback_url_);
        } else if (item_playing_since_ms_ > 0) {
            item_elapsed_ms_ = playback_elapsed_at(now_ms);
            item_playing_since_ms_ = 0;
        }
        if (play_state_ == AudioPlayState::Playing && new_state != AudioPlayState::Playing) {
            BROOKESIA_LOGI("Playback transition: %1%, source=%2%, elapsed_ms=%3%, pause_requested=%4%",
                           BROOKESIA_DESCRIBE_TO_STR(event),
                           playback_url_.starts_with("file://") ? "file" : "stream",
                           item_elapsed_ms_, pause_requested_);
        }
        play_state_ = new_state;
        if (new_state == AudioPlayState::Paused) {
            pause_requested_ = false;
            if (stop_for_pending_interrupt_) {
                return;
            }
        } else if (new_state == AudioPlayState::Idle) {
            pause_requested_ = false;
            if (stop_for_pending_interrupt_) {
                start_pending_interrupt_playback_after_idle();
                return;
            }
        } else if (new_state == AudioPlayState::Playing) {
            pause_requested_ = false;
        }

        bool should_publish_event = true;
        if (new_state == AudioPlayState::Playing) {
            if ((playlist_phase == PlaylistPhase::WaitingToStart) ||
                    (playlist_phase == PlaylistPhase::StartingItem)) {
                playlist_state_.phase = PlaylistPhase::PlayingCurrentItem;
                playlist_state_.allow_gap_idle_before_start = false;
                playlist_state_.gap_idle_published_before_start = false;
            }
            if (!is_first_url_of_loop) {
                should_publish_event = false;
            }
        } else if (new_state == AudioPlayState::Idle) {
            if (playlist_phase == PlaylistPhase::WaitingToStart) {
                if (playlist_state_.allow_gap_idle_before_start &&
                        !playlist_state_.gap_idle_published_before_start) {
                    playlist_state_.gap_idle_published_before_start = true;
                    should_publish_event = true;
                } else {
                    should_publish_event = false;
                }
            } else if (playlist_phase == PlaylistPhase::StartingItem) {
                should_publish_event = false;
            } else if (playlist_phase == PlaylistPhase::PlayingCurrentItem) {
                should_publish_event = false;
            }
        }

        if (should_publish_event) {
            auto result = publish_event(BROOKESIA_DESCRIBE_TO_STR(Helper::EventId::PlayStateChanged), {
                BROOKESIA_DESCRIBE_TO_STR(new_state)
            });
            BROOKESIA_CHECK_FALSE_EXECUTE(result, {}, {
                BROOKESIA_LOGE("Failed to publish play state changed event");
            });
        }

        if (new_state == AudioPlayState::Playing && helper::playback_focus.held()) {
            (void)sync_playback_focus();
        } else if (new_state == AudioPlayState::Paused && !helper::playback_focus.held()) {
            (void)sync_playback_focus();
        }
        if (new_state == AudioPlayState::Idle) {
            if (!focus_deferred_) focus_ticket_.clear();
            if (playlist_phase == PlaylistPhase::PlayingCurrentItem) {
                advance_playlist();
            } else if ((playlist_state_.phase == PlaylistPhase::Inactive) && is_processing_queue_) {
                process_playback_queue();
            }
        }
    };
    auto task_scheduler = get_task_scheduler();
    BROOKESIA_CHECK_NULL_EXIT(task_scheduler, "Task scheduler is not available");
    auto result = task_scheduler->post(task_func, nullptr, get_call_task_group());
    BROOKESIA_CHECK_FALSE_EXIT(result, "Failed to post play state changed task");
}


std::string AudioEncoder::get_component_version()
{
    return make_version(
               BROOKESIA_SERVICE_AUDIO_VER_MAJOR, BROOKESIA_SERVICE_AUDIO_VER_MINOR, BROOKESIA_SERVICE_AUDIO_VER_PATCH
           );
}
}
