/*
 * SD Card File Manager (文件): browse folders and open MP3/WAV/FLAC/AAC/M4A audio,
 * JPG/JPEG photos (HW JPEG), MJPG/MP4 media, and TXT/JSON/LOG files.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "modules/display/ui/media_decoder.hpp"
#include "modules/display/ui/round_keyboard.hpp"
#include "common.hpp"

class ScreenFiles : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenFiles();
    ~ScreenFiles();
    void on_storage_changed();

    bool owns_drag_at(const lv_point_t &point) const;

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    bool is_subview_open() const;
    void handle_back();
    lv_obj_t *root_obj() const { return root_; }

private:
    enum class FileKind : uint8_t {
        Dir = 0,
        Audio,
        Image,
        VideoMjpg,
        VideoMp4,
        Text,
        Other,
    };

    enum class View : uint8_t {
        Browser = 0,
        Photo,
        Video,
        Audio,
        Text,
    };

    struct Entry {
        std::string name;
        std::string full_path;
        FileKind kind = FileKind::Other;
        uint64_t size_bytes = 0;
        uint32_t card_generation = 0;
    };

    void build_ui();
    void destroy_ui();
    void set_view(View v);
    void load_dir(const std::string &dir_path, size_t offset = 0);
    void render_dir_rows();
    void cancel_dir_load();
    void open_entry(const Entry &e);
    void open_photo(const std::string &path, const std::string &name);
    void open_video(const std::string &path, const std::string &name);
    void open_audio(const std::string &path, const std::string &name, bool is_mp4);
    void open_text(const std::string &path, const std::string &name);
    void close_media();
    void refresh_audio_status();
    void toggle_audio();
    void toggle_video_pause();
    void toggle_video_fit();
    void open_action_modal(const Entry &e);
    void close_action_modals();
    void open_delete_confirm();
    void execute_delete_selected();
    void open_rename_modal();
    void execute_rename_selected(const std::string &new_name);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;

    /* Browser view */
    lv_obj_t *browser_view_ = nullptr;
    lv_obj_t *dir_title_ = nullptr;
    lv_obj_t *dir_info_ = nullptr;
    lv_obj_t *file_list_ = nullptr;
    lv_obj_t *prev_page_ = nullptr;
    lv_obj_t *next_page_ = nullptr;
    size_t dir_offset_ = 0;

    /* Image / Video (MP4 + MJPG) viewer */
    lv_obj_t *media_view_ = nullptr;
    lv_obj_t *media_img_ = nullptr;
    lv_obj_t *media_hud_ = nullptr;
    lv_obj_t *media_title_ = nullptr;
    lv_obj_t *media_vid_hud_ = nullptr;
    lv_obj_t *media_vid_bar_ = nullptr;
    lv_obj_t *media_vid_time_ = nullptr;
    lv_obj_t *media_back_btn_ = nullptr;
    lv_obj_t *media_play_btn_ = nullptr;
    lv_obj_t *media_play_lbl_ = nullptr;
    lv_obj_t *media_fit_btn_ = nullptr;
    lv_obj_t *media_fit_lbl_ = nullptr;
    std::shared_ptr<uint16_t> photo_pixels_;
    std::shared_ptr<std::atomic<uint32_t>> media_request_ = std::make_shared<std::atomic<uint32_t>>(0);
    lv_image_dsc_t frame_dsc_{};
    std::shared_ptr<const uint16_t> video_pixels_;
    std::shared_ptr<media_decoder::VideoPlayer> video_player_;
    media_decoder::FitMode video_fit_mode_ = media_decoder::FitMode::Auto;
    media_decoder::FitMode video_effective_fit_ = media_decoder::FitMode::FillCircle;
    bool video_paused_ = false;

    /* Long-press file/folder action menu, delete confirm modal, and circular rename keyboard */
    lv_obj_t *action_modal_ = nullptr;
    lv_obj_t *action_title_ = nullptr;
    lv_obj_t *action_sub_ = nullptr;
    lv_obj_t *confirm_modal_ = nullptr;
    lv_obj_t *confirm_title_ = nullptr;
    lv_obj_t *confirm_sub_ = nullptr;
    lv_obj_t *rename_modal_ = nullptr;
    lv_obj_t *rename_field_lbl_ = nullptr;
    lv_obj_t *rename_hint_ = nullptr;
    watch_ui::RoundKeyboard rename_kb_{};
    std::string rename_text_;
    void update_rename_display();
    Entry selected_entry_{};
    bool has_selected_entry_ = false;
    bool long_press_consumed_ = false;

    /* Inline Audio viewer */
    lv_obj_t *audio_view_ = nullptr;
    lv_obj_t *audio_title_ = nullptr;
    lv_obj_t *audio_sub_ = nullptr;
    lv_obj_t *audio_play_lbl_ = nullptr;
    lv_obj_t *audio_vol_slider_ = nullptr;
    lv_obj_t *audio_progress_ = nullptr;
    lv_timer_t *audio_timer_ = nullptr;
    uint32_t audio_duration_ms_ = 0;
    int64_t last_volume_update_us_ = 0;
    std::string audio_url_;

    /* Text viewer */
    lv_obj_t *text_view_ = nullptr;
    lv_obj_t *text_title_ = nullptr;
    lv_obj_t *text_body_ = nullptr;

    View view_ = View::Browser;
    std::string current_dir_ = "/sdcard";
    std::vector<Entry> entries_;
    std::shared_ptr<std::atomic<uint32_t>> dir_request_ = std::make_shared<std::atomic<uint32_t>>(0);
    lv_timer_t *dir_rows_timer_ = nullptr;
    size_t dir_rows_built_ = 0;
    std::atomic<bool> is_active_{false};
};
