#include "modules/audio/media_focus.hpp"
#include "files.hpp"
#include "modules/general_services.hpp"
#include "esp_timer.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <utility>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/ai_agents.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/media/music_session.hpp"
#include "modules/storage/storage_manager.hpp"
#include "src/misc/cache/instance/lv_image_cache.h"
#include <unistd.h>

using namespace esp_brookesia;
using AudioHelper = service::helper::Audio;
using AudioPlaybackHelper = service::helper::AudioPlayback;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

constexpr const char *TAG = "ScreenFiles";
constexpr uint32_t kBg = 0x000000;
constexpr uint32_t kCard = 0x1A1B20;
constexpr uint32_t kCardHi = 0x262830;
constexpr uint32_t kBorder = 0x2E313B;
constexpr uint32_t kText = 0xF5F5F7;
constexpr uint32_t kSub = 0x8E8E93;
constexpr uint32_t kAccent = 0x0A84FF;

constexpr size_t kDirectoryPage = 64;
constexpr size_t kMaxPhotoBytes = 2 * 1024 * 1024;

inline lv_color_t col(uint32_t hex) { return lv_color_hex(hex); }

bool ends_with_ci(const char *s, const char *ext)
{
    if (!s || !ext) return false;
    const size_t sl = strlen(s), el = strlen(ext);
    return sl > el && strcasecmp(s + sl - el, ext) == 0;
}

std::string format_size(uint64_t bytes)
{
    char buf[32];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), "%.1f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        snprintf(buf, sizeof(buf), "%.0f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::string sd_path_to_file_url(const std::string &path)
{
    if (path.rfind("/sdcard/", 0) == 0) {
        return "file://sdcard/" + path.substr(8);
    }
    return "file://" + path;
}

lv_obj_t *make_circle_btn(lv_obj_t *parent, int x, int y, int sz, const char *txt,
                          uint32_t bg, uint32_t fg, const lv_font_t *font,
                          lv_event_cb_t cb, void *ud, lv_obj_t **lbl_out = nullptr)
{
    lv_obj_t *b = lv_obj_create(parent);
    watch_ui::style_card(b, bg, sz / 2, 0);
    watch_ui::attach_press_style(b, kCardHi);
    lv_obj_set_size(b, sz, sz);
    lv_obj_set_pos(b, round_ui::fit_control_x(x, y, sz, sz), y);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, col(fg), 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (lbl_out) *lbl_out = l;
    return b;
}

bool is_valid_rename_target(const std::string &name)
{
    if (name.empty() || name.size() > 63 || name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return true;
}

}  // namespace

ScreenFiles::ScreenFiles()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Files))
{
    init_screen_ = lv_screen_active();
    build_ui();
}

ScreenFiles::~ScreenFiles()
{
    cancel_dir_load();
    close_media();
    destroy_ui();
}

bool ScreenFiles::is_subview_open() const
{
    const bool modal_open =
        (action_modal_ && !lv_obj_has_flag(action_modal_, LV_OBJ_FLAG_HIDDEN)) ||
        (confirm_modal_ && !lv_obj_has_flag(confirm_modal_, LV_OBJ_FLAG_HIDDEN)) ||
        (rename_modal_ && !lv_obj_has_flag(rename_modal_, LV_OBJ_FLAG_HIDDEN));
    return modal_open || view_ != View::Browser || current_dir_ != "/sdcard";
}

void ScreenFiles::handle_back()
{
    if (confirm_modal_ && !lv_obj_has_flag(confirm_modal_, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(confirm_modal_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (rename_modal_ && !lv_obj_has_flag(rename_modal_, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(rename_modal_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (action_modal_ && !lv_obj_has_flag(action_modal_, LV_OBJ_FLAG_HIDDEN)) {
        close_action_modals();
        return;
    }
    if (view_ != View::Browser) {
        close_media();
        set_view(View::Browser);
        return;
    }
    if (current_dir_ != "/sdcard") {
        const size_t slash = current_dir_.rfind('/');
        if (slash != std::string::npos && slash > 0) {
            std::string parent = current_dir_.substr(0, slash);
            if (parent.rfind("/sdcard", 0) != 0) parent = "/sdcard";
            load_dir(parent);
        } else {
            load_dir("/sdcard");
        }
    }
}

void ScreenFiles::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(root_, col(kBg), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- 1. Browser View ---- */
    browser_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(browser_view_);
    lv_obj_set_size(browser_view_, 360, 360);
    lv_obj_remove_flag(browser_view_, LV_OBJ_FLAG_SCROLLABLE);

    make_circle_btn(browser_view_, 82, 42, 40, WI_BACK, kCard, kText, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->current_dir_ != "/sdcard") {
            self->handle_back();
        } else {
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
        }
    }, this);

    dir_title_ = lv_label_create(browser_view_);
    lv_obj_set_style_text_font(dir_title_, &font_ui_20, 0);
    lv_obj_set_style_text_color(dir_title_, col(kText), 0);
    lv_obj_set_width(dir_title_, 104);
    lv_label_set_long_mode(dir_title_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(dir_title_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(dir_title_, "文件");
    lv_obj_align(dir_title_, LV_ALIGN_TOP_MID, 0, 50);

    make_circle_btn(browser_view_, 238, 42, 40, WI_REFRESH, kCard, kText, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) {
            self->load_dir(self->current_dir_);
        }
    }, this);

    dir_info_ = lv_label_create(browser_view_);
    lv_obj_set_style_text_font(dir_info_, &font_ui_14, 0);
    lv_obj_set_style_text_color(dir_info_, col(kSub), 0);
    lv_label_set_text(dir_info_, "SD卡");
    lv_obj_align(dir_info_, LV_ALIGN_TOP_MID, 0, 80);

    file_list_ = lv_obj_create(browser_view_);
    lv_obj_remove_style_all(file_list_);
    lv_obj_set_size(file_list_, 272, 174);
    lv_obj_align(file_list_, LV_ALIGN_TOP_MID, 0, 102);
    lv_obj_add_flag(file_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(file_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(file_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(file_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(file_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(file_list_, 8, 0);
    lv_obj_set_style_pad_bottom(file_list_, 48, 0);

    const auto turn_page = [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(event));
        if (!self || self->entries_.empty()) return;
        if (self->entries_.front().card_generation != storage::sd_generation()) {
            self->load_dir("/sdcard");
            return;
        }
        const bool next = lv_event_get_current_target(event) == self->next_page_;
        const auto at = self->dir_offset_;
        self->load_dir(self->current_dir_, next ? at + kDirectoryPage : at - std::min(at, kDirectoryPage));
    };
    prev_page_ = make_circle_btn(browser_view_, 126, 280, 40, "上页", kCard, kText, &font_ui_14, turn_page, this);
    next_page_ = make_circle_btn(browser_view_, 194, 280, 40, "下页", kCard, kText, &font_ui_14, turn_page, this);
    lv_obj_add_flag(prev_page_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(next_page_, LV_OBJ_FLAG_HIDDEN);

    /* ---- 2. Photo / Video Media View (Adaptive Circular Viewport) ---- */
    media_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(media_view_);
    lv_obj_set_size(media_view_, 360, 360);
    lv_obj_set_style_bg_color(media_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(media_view_, LV_OPA_COVER, 0);
    lv_obj_add_flag(media_view_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(media_view_, LV_OBJ_FLAG_SCROLLABLE);
    auto toggle_hud_cb = [](lv_event_t *e) {
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e));
        if (!self || !self->media_hud_) return;
        const bool hid = lv_obj_has_flag(self->media_hud_, LV_OBJ_FLAG_HIDDEN);
        if (hid) lv_obj_remove_flag(self->media_hud_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(self->media_hud_, LV_OBJ_FLAG_HIDDEN);
    };
    lv_obj_add_event_cb(media_view_, toggle_hud_cb, LV_EVENT_SHORT_CLICKED, this);

    media_img_ = lv_image_create(media_view_);
    lv_obj_set_size(media_img_, 246, 246);
    lv_obj_center(media_img_);
    lv_obj_add_flag(media_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(media_img_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->view_ == View::Video) {
            self->toggle_video_fit();
            if (self->media_hud_) lv_obj_remove_flag(self->media_hud_, LV_OBJ_FLAG_HIDDEN);
        } else if (self->media_hud_) {
            const bool hid = lv_obj_has_flag(self->media_hud_, LV_OBJ_FLAG_HIDDEN);
            if (hid) lv_obj_remove_flag(self->media_hud_, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(self->media_hud_, LV_OBJ_FLAG_HIDDEN);
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    media_hud_ = lv_obj_create(media_view_);
    lv_obj_remove_style_all(media_hud_);
    lv_obj_set_size(media_hud_, 360, 360);
    lv_obj_set_style_bg_opa(media_hud_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(media_hud_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(media_hud_, LV_OBJ_FLAG_SCROLLABLE);

    media_title_ = lv_label_create(media_hud_);
    lv_obj_set_style_text_font(media_title_, &font_ui_14, 0);
    lv_obj_set_style_text_color(media_title_, col(kText), 0);
    lv_obj_set_style_bg_color(media_title_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(media_title_, 175, 0);
    lv_obj_set_style_radius(media_title_, 12, 0);
    lv_obj_set_style_pad_hor(media_title_, 12, 0);
    lv_obj_set_style_pad_ver(media_title_, 4, 0);
    lv_obj_set_width(media_title_, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(media_title_, 210, 0);
    lv_label_set_long_mode(media_title_, LV_LABEL_LONG_DOT);
    lv_obj_align(media_title_, LV_ALIGN_TOP_MID, 0, 22);

    /* Video progress capsule (y = 224..256, inside R_safe=174) */
    media_vid_hud_ = lv_obj_create(media_hud_);
    lv_obj_remove_style_all(media_vid_hud_);
    lv_obj_set_size(media_vid_hud_, 216, 32);
    lv_obj_align(media_vid_hud_, LV_ALIGN_TOP_MID, 0, 224);
    lv_obj_set_style_bg_color(media_vid_hud_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(media_vid_hud_, 175, 0);
    lv_obj_set_style_radius(media_vid_hud_, 14, 0);
    lv_obj_remove_flag(media_vid_hud_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(media_vid_hud_, LV_OBJ_FLAG_HIDDEN);

    media_vid_bar_ = lv_bar_create(media_vid_hud_);
    lv_obj_set_size(media_vid_bar_, 188, 5);
    lv_obj_align(media_vid_bar_, LV_ALIGN_TOP_MID, 0, 6);
    lv_bar_set_range(media_vid_bar_, 0, 100);
    lv_bar_set_value(media_vid_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(media_vid_bar_, lv_color_hex(0x2A3240), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(media_vid_bar_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(media_vid_bar_, col(kAccent), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(media_vid_bar_, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(media_vid_bar_, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(media_vid_bar_, 3, LV_PART_INDICATOR);

    media_vid_time_ = lv_label_create(media_vid_hud_);
    lv_obj_set_style_text_font(media_vid_time_, &font_ui_14, 0);
    lv_obj_set_style_text_color(media_vid_time_, col(kText), 0);
    lv_label_set_text(media_vid_time_, "00:00");
    lv_obj_align(media_vid_time_, LV_ALIGN_BOTTOM_MID, 0, -2);

    /* Bottom safe-zone controls: Back | Play/Pause (Video) | Adaptive/Fill (Video) */
    media_back_btn_ = make_circle_btn(media_hud_, 90, 268, 48, WI_BACK, 0x1C1C22, kText, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->handle_back();
    }, this);

    media_play_btn_ = make_circle_btn(media_hud_, 156, 268, 48, WI_PAUSE, kAccent, 0xFFFFFF, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->toggle_video_pause();
    }, this, &media_play_lbl_);

    media_fit_btn_ = make_circle_btn(media_hud_, 222, 268, 48, "适应", 0x1C1C22, kText, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->toggle_video_fit();
    }, this, &media_fit_lbl_);

    lv_obj_add_flag(media_view_, LV_OBJ_FLAG_HIDDEN);

    /* ---- 3. Minimalist Inline Audio View ---- */
    audio_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(audio_view_);
    lv_obj_set_size(audio_view_, 360, 360);
    lv_obj_set_style_bg_color(audio_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(audio_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(audio_view_, LV_OBJ_FLAG_SCROLLABLE);

    make_circle_btn(audio_view_, 163, 28, 34, WI_BACK, kCard, kText, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->handle_back();
    }, this);

    audio_title_ = lv_label_create(audio_view_);
    lv_obj_set_style_text_font(audio_title_, &font_ui_20, 0);
    lv_obj_set_style_text_color(audio_title_, col(kText), 0);
    lv_obj_set_width(audio_title_, 268);
    lv_label_set_long_mode(audio_title_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(audio_title_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(audio_title_, LV_ALIGN_TOP_MID, 0, 96);

    audio_sub_ = lv_label_create(audio_view_);
    lv_obj_set_style_text_font(audio_sub_, &font_ui_14, 0);
    lv_obj_set_style_text_color(audio_sub_, col(kSub), 0);
    lv_obj_align(audio_sub_, LV_ALIGN_TOP_MID, 0, 130);

    audio_progress_ = lv_bar_create(audio_view_);
    lv_obj_set_size(audio_progress_, 208, 5);
    lv_obj_align(audio_progress_, LV_ALIGN_TOP_MID, 0, 157);
    lv_bar_set_range(audio_progress_, 0, 1000);
    lv_obj_set_style_bg_color(audio_progress_, col(kCardHi), LV_PART_MAIN);
    lv_obj_set_style_bg_color(audio_progress_, col(0xFFFFFF), LV_PART_INDICATOR);

    make_circle_btn(audio_view_, 146, 174, 68, WI_PAUSE, 0xFFFFFF, 0x0A0A0D, &font_icons_28, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e));
        if (self) self->toggle_audio();
    }, this, &audio_play_lbl_);

    audio_vol_slider_ = lv_slider_create(audio_view_);
    lv_obj_set_size(audio_vol_slider_, 208, 12);
    lv_obj_align(audio_vol_slider_, LV_ALIGN_TOP_MID, 0, 278);
    lv_slider_set_range(audio_vol_slider_, 0, 100);
    lv_slider_set_value(audio_vol_slider_, 60, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(audio_vol_slider_, col(kCardHi), LV_PART_MAIN);
    lv_obj_set_style_bg_color(audio_vol_slider_, col(0xFFFFFF), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(audio_vol_slider_, col(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_pad_all(audio_vol_slider_, 3, LV_PART_KNOB);
    lv_obj_add_event_cb(audio_vol_slider_, [](lv_event_t *e) {
        const auto code = lv_event_get_code(e);
        if (code != LV_EVENT_VALUE_CHANGED && code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) return;
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e));
        const int64_t now_us = esp_timer_get_time();
        if (code == LV_EVENT_VALUE_CHANGED && now_us - self->last_volume_update_us_ < 40000) return;
        self->last_volume_update_us_ = now_us;
        GeneralServices::get_instance().set_user_volume(lv_slider_get_value(self->audio_vol_slider_));
    }, LV_EVENT_ALL, this);
    lv_obj_add_flag(audio_view_, LV_OBJ_FLAG_HIDDEN);

    /* ---- 4. Text Reader View ---- */
    text_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(text_view_);
    lv_obj_set_size(text_view_, 360, 360);
    lv_obj_set_style_bg_color(text_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(text_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(text_view_, LV_OBJ_FLAG_SCROLLABLE);

    make_circle_btn(text_view_, 72, 26, 34, WI_BACK, kCard, kText, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->handle_back();
    }, this);

    text_title_ = lv_label_create(text_view_);
    lv_obj_set_style_text_font(text_title_, &font_ui_20, 0);
    lv_obj_set_style_text_color(text_title_, col(kText), 0);
    lv_obj_set_width(text_title_, 170);
    lv_label_set_long_mode(text_title_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(text_title_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(text_title_, LV_ALIGN_TOP_MID, 14, 31);

    lv_obj_t *scroll = lv_obj_create(text_view_);
    lv_obj_remove_style_all(scroll);
    lv_obj_set_size(scroll, 260, 240);
    lv_obj_align(scroll, LV_ALIGN_TOP_MID, 0, 74);
    lv_obj_add_flag(scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_bottom(scroll, 40, 0);

    text_body_ = lv_label_create(scroll);
    lv_obj_set_style_text_font(text_body_, &font_ui_14, 0);
    lv_obj_set_style_text_color(text_body_, col(kText), 0);
    lv_obj_set_width(text_body_, 256);
    lv_label_set_long_mode(text_body_, LV_LABEL_LONG_WRAP);
    lv_obj_add_flag(text_view_, LV_OBJ_FLAG_HIDDEN);

    /* ---- 5. Long-Press File/Folder Action Sheet Modal ---- */
    action_modal_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(action_modal_);
    lv_obj_set_size(action_modal_, 360, 360);
    lv_obj_set_style_bg_color(action_modal_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(action_modal_, 195, 0);
    lv_obj_add_flag(action_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(action_modal_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(action_modal_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(action_modal_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e));
        if (self && lv_event_get_target(e) == self->action_modal_) self->close_action_modals();
    }, LV_EVENT_SHORT_CLICKED, this);

    lv_obj_t *act_card = lv_obj_create(action_modal_);
    watch_ui::style_card(act_card, kCard, 22, 0);
    lv_obj_set_size(act_card, 236, 206);
    lv_obj_center(act_card);
    lv_obj_set_flex_flow(act_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(act_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(act_card, 12, 0);
    lv_obj_set_style_pad_row(act_card, 8, 0);
    lv_obj_remove_flag(act_card, LV_OBJ_FLAG_SCROLLABLE);

    action_title_ = lv_label_create(act_card);
    lv_obj_set_width(action_title_, 208);
    lv_obj_set_style_text_font(action_title_, &font_ui_14, 0);
    lv_obj_set_style_text_color(action_title_, col(kText), 0);
    lv_obj_set_style_text_align(action_title_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(action_title_, LV_LABEL_LONG_DOT);
    lv_label_set_text(action_title_, "操作");

    action_sub_ = lv_label_create(act_card);
    lv_obj_set_width(action_sub_, 208);
    lv_obj_set_style_text_font(action_sub_, &font_ui_14, 0);
    lv_obj_set_style_text_color(action_sub_, col(kSub), 0);
    lv_obj_set_style_text_align(action_sub_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(action_sub_, "");

    auto make_modal_pill = [](lv_obj_t *parent, const char *txt, uint32_t bg, uint32_t fg,
                              int w, int h, lv_event_cb_t cb, void *ud) {
        lv_obj_t *b = lv_obj_create(parent);
        watch_ui::style_card(b, bg, h / 2, 0);
        watch_ui::attach_press_style(b, kCardHi);
        lv_obj_set_size(b, w, h);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, ud);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(fg), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        return b;
    };

    make_modal_pill(act_card, "重命名", kAccent, 0xFFFFFF, 192, 38, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->open_rename_modal();
    }, this);
    make_modal_pill(act_card, "删除", 0xEF4444, 0xFFFFFF, 192, 38, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->open_delete_confirm();
    }, this);
    make_modal_pill(act_card, "取消", kCardHi, kText, 192, 34, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->close_action_modals();
    }, this);

    /* ---- 6. Delete Confirmation Modal (2nd-step safety check) ---- */
    confirm_modal_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(confirm_modal_);
    lv_obj_set_size(confirm_modal_, 360, 360);
    lv_obj_set_style_bg_color(confirm_modal_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(confirm_modal_, 210, 0);
    lv_obj_add_flag(confirm_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(confirm_modal_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(confirm_modal_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(confirm_modal_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e));
        if (self && lv_event_get_target(e) == self->confirm_modal_) {
            lv_obj_add_flag(self->confirm_modal_, LV_OBJ_FLAG_HIDDEN);
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    lv_obj_t *cf_card = lv_obj_create(confirm_modal_);
    watch_ui::style_card(cf_card, kCard, 22, 0);
    lv_obj_set_size(cf_card, 244, 168);
    lv_obj_center(cf_card);
    lv_obj_set_flex_flow(cf_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cf_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(cf_card, 14, 0);
    lv_obj_set_style_pad_row(cf_card, 10, 0);
    lv_obj_remove_flag(cf_card, LV_OBJ_FLAG_SCROLLABLE);

    confirm_title_ = lv_label_create(cf_card);
    lv_obj_set_width(confirm_title_, 214);
    lv_obj_set_style_text_font(confirm_title_, &font_ui_20, 0);
    lv_obj_set_style_text_color(confirm_title_, col(kText), 0);
    lv_obj_set_style_text_align(confirm_title_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(confirm_title_, "确认删除?");

    confirm_sub_ = lv_label_create(cf_card);
    lv_obj_set_width(confirm_sub_, 214);
    lv_obj_set_style_text_font(confirm_sub_, &font_ui_14, 0);
    lv_obj_set_style_text_color(confirm_sub_, col(kSub), 0);
    lv_obj_set_style_text_align(confirm_sub_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(confirm_sub_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(confirm_sub_, "");

    lv_obj_t *cf_row = lv_obj_create(cf_card);
    lv_obj_remove_style_all(cf_row);
    lv_obj_set_size(cf_row, 212, 40);
    lv_obj_set_flex_flow(cf_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(cf_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(cf_row, LV_OBJ_FLAG_SCROLLABLE);
    make_modal_pill(cf_row, "取消", kCardHi, kText, 96, 38, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) {
            if (self->confirm_modal_) lv_obj_add_flag(self->confirm_modal_, LV_OBJ_FLAG_HIDDEN);
        }
    }, this);
    make_modal_pill(cf_row, "确认删除", 0xEF4444, 0xFFFFFF, 104, 38, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->execute_delete_selected();
    }, this);

    /* ---- 7. Circular Rename Keyboard Modal (Shared RoundKeyboard) ---- */
    rename_modal_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(rename_modal_);
    lv_obj_set_size(rename_modal_, 360, 360);
    lv_obj_set_style_bg_color(rename_modal_, col(kBg), 0);
    lv_obj_set_style_bg_opa(rename_modal_, LV_OPA_COVER, 0);
    lv_obj_add_flag(rename_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(rename_modal_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(rename_modal_, LV_OBJ_FLAG_HIDDEN);

    rename_hint_ = lv_label_create(rename_modal_);
    lv_obj_set_style_text_font(rename_hint_, &font_ui_14, 0);
    lv_obj_set_style_text_color(rename_hint_, col(kSub), 0);
    lv_obj_set_width(rename_hint_, 170);
    lv_label_set_long_mode(rename_hint_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(rename_hint_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(rename_hint_, "重命名文件");
    lv_obj_align(rename_hint_, LV_ALIGN_TOP_MID, 0, 18);

    lv_obj_t *rn_back = make_modal_pill(rename_modal_, "取消", kCard, kText, 56, 30, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) {
            if (self->rename_modal_) lv_obj_add_flag(self->rename_modal_, LV_OBJ_FLAG_HIDDEN);
        }
    }, this);
    lv_obj_set_pos(rn_back, 76, 44);

    lv_obj_t *rn_box = lv_obj_create(rename_modal_);
    lv_obj_remove_style_all(rn_box);
    lv_obj_set_size(rn_box, 248, 34);
    lv_obj_set_pos(rn_box, 56, 78);
    lv_obj_set_style_bg_color(rn_box, col(kCard), 0);
    lv_obj_set_style_bg_opa(rn_box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(rn_box, 14, 0);
    lv_obj_set_style_border_width(rn_box, 2, 0);
    lv_obj_set_style_border_color(rn_box, col(watch_ui::theme().accent), 0);
    lv_obj_set_style_pad_hor(rn_box, 12, 0);
    lv_obj_remove_flag(rn_box, LV_OBJ_FLAG_SCROLLABLE);

    rename_field_lbl_ = lv_label_create(rn_box);
    lv_obj_set_style_text_font(rename_field_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(rename_field_lbl_, col(kText), 0);
    lv_obj_set_width(rename_field_lbl_, 224);
    lv_label_set_long_mode(rename_field_lbl_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_align(rename_field_lbl_, LV_ALIGN_LEFT_MID, 0, 0);

    rename_kb_.create(rename_modal_, 116, "确认", {
        .on_char = [this](char c) {
            if (rename_text_.size() < 63) {
                rename_text_.push_back(c);
                update_rename_display();
            }
        },
        .on_backspace = [this]() {
            while (!rename_text_.empty()) {
                const uint8_t b = static_cast<uint8_t>(rename_text_.back());
                rename_text_.pop_back();
                if ((b & 0xC0) != 0x80) break;
            }
            update_rename_display();
        },
        .on_confirm = [this]() {
            execute_rename_selected(rename_text_);
        },
        .on_mode_changed = {},
    });
}

void ScreenFiles::destroy_ui()
{
    rename_kb_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = browser_view_ = dir_title_ = dir_info_ = file_list_ = prev_page_ = next_page_ = nullptr;
    media_view_ = media_img_ = media_hud_ = media_title_ = nullptr;
    media_vid_hud_ = media_vid_bar_ = media_vid_time_ = nullptr;
    media_back_btn_ = media_play_btn_ = media_play_lbl_ = media_fit_btn_ = media_fit_lbl_ = nullptr;
    audio_view_ = audio_title_ = audio_sub_ = audio_play_lbl_ = audio_vol_slider_ = audio_progress_ = nullptr;
    text_view_ = text_title_ = text_body_ = nullptr;
    action_modal_ = action_title_ = action_sub_ = nullptr;
    confirm_modal_ = confirm_title_ = confirm_sub_ = nullptr;
    rename_modal_ = rename_field_lbl_ = rename_hint_ = nullptr;
}

void ScreenFiles::set_view(View v)
{
    const auto previous = view_;
    view_ = v;
    auto vis = [](lv_obj_t *o, bool on) {
        if (!o) return;
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    vis(browser_view_, v == View::Browser);
    vis(media_view_, v == View::Photo || v == View::Video);
    vis(media_vid_hud_, v == View::Video);
    vis(media_play_btn_, v == View::Video);
    vis(media_fit_btn_, false);
    if (media_back_btn_) {
        lv_obj_set_pos(media_back_btn_, v == View::Video ? 118 : 156, 268);
    }
    if (media_play_btn_) {
        lv_obj_set_pos(media_play_btn_, 194, 268);
    }
    vis(audio_view_, v == View::Audio);
    vis(text_view_, v == View::Text);
    if (v == previous || lv_screen_active() != root_) return;
    if (v == View::Browser) watch_ui::slide_in_x(browser_view_, -20, 130);
    else if (v == View::Audio) watch_ui::slide_in_x(audio_view_, 20, 130);
    else if (v == View::Text) watch_ui::slide_in_x(text_view_, 20, 130);
    else {
        watch_ui::slide_in_y(media_back_btn_, 8, 120);
        if (v == View::Video) watch_ui::slide_in_y(media_vid_hud_, 8, 120);
    }
}

void ScreenFiles::close_media()
{
    ++*media_request_;
    if (video_player_) {
        video_player_->stop();
        video_player_.reset();
    }
    if (media_img_) lv_image_set_src(media_img_, nullptr);
    lv_image_cache_drop(&frame_dsc_);
    video_pixels_.reset();
    if (photo_pixels_) {
        photo_pixels_.reset();
    }
    if (audio_timer_) {
        lv_timer_delete(audio_timer_);
        audio_timer_ = nullptr;
    }
    video_paused_ = false;

}

void ScreenFiles::load_dir(const std::string &dir_path, size_t offset)
{
    cancel_dir_load();
    current_dir_ = dir_path;
    entries_.clear();

    if (dir_title_) {
        if (dir_path == "/sdcard") {
            lv_label_set_text(dir_title_, "SD卡");
        } else {
            const size_t pos = dir_path.rfind('/');
            const std::string bn = (pos != std::string::npos) ? dir_path.substr(pos + 1) : dir_path;
            const std::string clean = watch_ui::sanitize_text(bn, &font_ui_20);
            lv_label_set_text(dir_title_, !clean.empty() ? clean.c_str() : "文件夹");
        }
    }

    if (file_list_) {
        lv_obj_clean(file_list_);
        lv_obj_scroll_to_y(file_list_, 0, LV_ANIM_OFF);
    }
    if (prev_page_) lv_obj_add_flag(prev_page_, LV_OBJ_FLAG_HIDDEN);
    if (next_page_) lv_obj_add_flag(next_page_, LV_OBJ_FLAG_HIDDEN);
    const auto expected_card = storage::sd_generation();

    if (dir_info_) lv_label_set_text(dir_info_, "正在读取");
    auto generation = dir_request_;
    const uint32_t request = generation->load();
    if (!Display::get_instance().send_storage_task([this, dir_path, generation, request, offset, expected_card]() {
        if (generation->load() != request) return;
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            Display::get_instance().send_display_task([this, generation, request]() {
                if (generation->load() == request && dir_info_) lv_label_set_text(dir_info_, storage::sd_unavailable_message());
            });
            return;
        }
        const auto card_generation = storage::sd_generation();
        storage::DirectoryPage page;
        const bool opened = (!offset || card_generation == expected_card) &&
            storage::list_user_dir(dir_path, offset, kDirectoryPage, page, true, generation.get(), request) == 200;
        if (generation->load() != request) return;
        std::vector<Entry> entries;
        entries.reserve(page.entries.size());
        for (auto &item : page.entries) {
            Entry e{};
            e.card_generation = card_generation;
            e.name = std::move(item.name);
            e.full_path = dir_path + "/" + e.name;
            if (item.is_dir) {
                e.kind = FileKind::Dir;
            } else {
                e.size_bytes = item.size;
                if (ends_with_ci(e.name.c_str(), ".mp3") || ends_with_ci(e.name.c_str(), ".wav") ||
                    ends_with_ci(e.name.c_str(), ".flac") || ends_with_ci(e.name.c_str(), ".aac") ||
                    ends_with_ci(e.name.c_str(), ".ogg") || ends_with_ci(e.name.c_str(), ".m4a")) {
                    e.kind = FileKind::Audio;
                } else if (ends_with_ci(e.name.c_str(), ".jpg") || ends_with_ci(e.name.c_str(), ".jpeg")) {
                    e.kind = FileKind::Image;
                } else if (ends_with_ci(e.name.c_str(), ".mjpg") || ends_with_ci(e.name.c_str(), ".mjpeg")) {
                    e.kind = FileKind::VideoMjpg;
                } else if (ends_with_ci(e.name.c_str(), ".mp4") || ends_with_ci(e.name.c_str(), ".m4v") ||
                           ends_with_ci(e.name.c_str(), ".mov")) {
                    e.kind = FileKind::VideoMp4;
                } else if (ends_with_ci(e.name.c_str(), ".txt") || ends_with_ci(e.name.c_str(), ".log") ||
                           ends_with_ci(e.name.c_str(), ".json") || ends_with_ci(e.name.c_str(), ".md")) {
                    e.kind = FileKind::Text;
                } else {
                    e.kind = FileKind::Other;
                }
            }
            entries.push_back(std::move(e));
        }

        uint64_t free = 0;
        const auto capacity = storage::check_sd_space(0, 0, &free);
        Display::get_instance().send_display_task(
            [this, generation, request, opened, entries = std::move(entries), capacity, free, card_generation,
             offset, more = page.has_more]() mutable {
                if (generation->load() != request) return;
                if (!opened || !storage::sd_ready() || card_generation != storage::sd_generation()) {
                    if (dir_info_) lv_label_set_text(dir_info_, storage::sd_ready() ? "无法读取" : storage::sd_unavailable_message());
                    return;
                }
                if (offset && entries.empty()) {
                    load_dir(current_dir_); // Directory shrank while browsing.
                    return;
                }
                entries_ = std::move(entries);
                dir_offset_ = offset;
                lv_obj_set_flag(prev_page_, LV_OBJ_FLAG_HIDDEN, !offset);
                lv_obj_set_flag(next_page_, LV_OBJ_FLAG_HIDDEN, !more);
                if (dir_info_) {
                    char buf[64], detail[32];
                    if (capacity == storage::SdSpace::Ready) {
                        snprintf(detail, sizeof(detail), "可用 %.1fGB", static_cast<double>(free) / (1024 * 1024 * 1024));
                    } else {
                        snprintf(detail, sizeof(detail), "%s", storage::sd_space_message(capacity));
                    }
                    if (offset || more) {
                        snprintf(buf, sizeof(buf), "第 %u 页 / %s", static_cast<unsigned>(offset / kDirectoryPage + 1), detail);
                    } else {
                        snprintf(buf, sizeof(buf), "%u 项 / %s", static_cast<unsigned>(entries_.size()), detail);
                    }
                    lv_label_set_text(dir_info_, buf);
                }
                render_dir_rows();
                if (dir_rows_built_ < entries_.size()) {
                    dir_rows_timer_ = lv_timer_create([](lv_timer_t *timer) {
                        auto *self = static_cast<ScreenFiles *>(lv_timer_get_user_data(timer));
                        self->render_dir_rows();
                        if (self->dir_rows_built_ == self->entries_.size()) {
                            self->dir_rows_timer_ = nullptr;
                            lv_timer_delete(timer);
                        }
                    }, 16, this);
                }
            });
    })) {
        if (dir_info_) lv_label_set_text(dir_info_, "无法读取");
    }
}

void ScreenFiles::cancel_dir_load()
{
    ++*dir_request_;
    if (dir_rows_timer_) {
        lv_timer_delete(dir_rows_timer_);
        dir_rows_timer_ = nullptr;
    }
    dir_rows_built_ = 0;
}

void ScreenFiles::render_dir_rows()
{
    if (!file_list_) return;
    if (!entries_.empty() && panel_ && lv_anim_get(panel_, nullptr)) return;

    if (entries_.empty()) {
        lv_obj_t *empty = lv_label_create(file_list_);
        lv_obj_set_style_text_font(empty, &font_ui_14, 0);
        lv_obj_set_style_text_color(empty, col(kSub), 0);
        lv_label_set_text(empty, "空文件夹");
        lv_obj_set_style_pad_top(empty, 60, 0);
        return;
    }

    const size_t end = std::min(dir_rows_built_ + 8, entries_.size());
    for (; dir_rows_built_ < end; ++dir_rows_built_) {
        const size_t i = dir_rows_built_;
        const auto &e = entries_[i];
        uint32_t disc_col = 0x6366F1;
        const char *ico_str = WI_INFO;
        std::string sub_str;
        switch (e.kind) {
        case FileKind::Dir:
            disc_col = 0xF59E0B; ico_str = WI_FOLDER; sub_str = "文件夹"; break;
        case FileKind::Audio:
            disc_col = 0x22C55E; ico_str = WI_MUSIC; sub_str = "音频 / " + format_size(e.size_bytes); break;
        case FileKind::Image:
            disc_col = 0x38BDF8; ico_str = WI_ALBUM; sub_str = "图片 / " + format_size(e.size_bytes); break;
        case FileKind::VideoMjpg:
            disc_col = 0xF97316; ico_str = WI_VIDEO; sub_str = "录像 / " + format_size(e.size_bytes); break;
        case FileKind::VideoMp4:
            disc_col = 0xF97316; ico_str = WI_VIDEO; sub_str = "MP4 / " + format_size(e.size_bytes); break;
        case FileKind::Text:
            disc_col = 0x64748B; ico_str = WI_INFO; sub_str = "文档 / " + format_size(e.size_bytes); break;
        default:
            disc_col = 0x3F3F46; ico_str = WI_INFO; sub_str = format_size(e.size_bytes); break;
        }

        lv_obj_t *row = lv_obj_create(file_list_);
        watch_ui::style_card(row, kCard, 20, 0);
        watch_ui::attach_press_style(row, kCardHi);
        lv_obj_set_size(row, 270, 56);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLL_ON_FOCUS);

        lv_obj_t *badge = lv_obj_create(row);
        lv_obj_remove_style_all(badge);
        lv_obj_set_size(badge, 36, 36);
        lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(badge, col(disc_col), 0);
        lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
        lv_obj_align(badge, LV_ALIGN_LEFT_MID, 10, 0);
        lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);

        if (e.kind == FileKind::Dir) {
            lv_obj_t *ftab = lv_obj_create(badge);
            lv_obj_remove_style_all(ftab);
            lv_obj_set_size(ftab, 9, 5);
            lv_obj_set_pos(ftab, 8, 9);
            lv_obj_set_style_radius(ftab, 2, 0);
            lv_obj_set_style_bg_color(ftab, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(ftab, LV_OPA_COVER, 0);
            lv_obj_remove_flag(ftab, LV_OBJ_FLAG_CLICKABLE);

            lv_obj_t *fbody = lv_obj_create(badge);
            lv_obj_remove_style_all(fbody);
            lv_obj_set_size(fbody, 20, 14);
            lv_obj_set_pos(fbody, 8, 12);
            lv_obj_set_style_radius(fbody, 3, 0);
            lv_obj_set_style_bg_color(fbody, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(fbody, LV_OPA_COVER, 0);
            lv_obj_remove_flag(fbody, LV_OBJ_FLAG_CLICKABLE);

            lv_obj_t *fline = lv_obj_create(fbody);
            lv_obj_remove_style_all(fline);
            lv_obj_set_size(fline, 14, 2);
            lv_obj_set_pos(fline, 3, 3);
            lv_obj_set_style_bg_color(fline, col(disc_col), 0);
            lv_obj_set_style_bg_opa(fline, LV_OPA_COVER, 0);
            lv_obj_remove_flag(fline, LV_OBJ_FLAG_CLICKABLE);
        } else {
            lv_obj_t *gl = lv_label_create(badge);
            lv_obj_set_style_text_font(gl, &font_icons, 0);
            lv_obj_set_style_text_color(gl, lv_color_white(), 0);
            lv_label_set_text(gl, ico_str);
            lv_obj_center(gl);
        }

        lv_obj_t *nm = lv_label_create(row);
        lv_obj_set_style_text_font(nm, &font_ui_14, 0);
        lv_obj_set_style_text_color(nm, col(kText), 0);
        lv_obj_set_width(nm, 186);
        lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
        const std::string clean = watch_ui::sanitize_text(e.name, &font_ui_14);
        lv_label_set_text(nm, clean.empty() ? "文件" : clean.c_str());
        lv_obj_align(nm, LV_ALIGN_LEFT_MID, 56, -9);

        lv_obj_t *sb = lv_label_create(row);
        lv_obj_set_style_text_font(sb, &font_ui_14, 0);
        lv_obj_set_style_text_color(sb, col(kSub), 0);
        lv_label_set_text(sb, sub_str.c_str());
        lv_obj_align(sb, LV_ALIGN_LEFT_MID, 56, 10);

        if (e.kind == FileKind::Dir) {
            lv_obj_t *ch = lv_label_create(row);
            lv_obj_set_style_text_font(ch, &font_icons, 0);
            lv_obj_set_style_text_color(ch, col(kSub), 0);
            lv_label_set_text(ch, WI_CHEV_R);
            lv_obj_align(ch, LV_ALIGN_RIGHT_MID, -12, 0);
        }

        lv_obj_set_user_data(row, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
        lv_obj_add_event_cb(row, [](lv_event_t *ev) {
            auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(ev));
            auto *obj = static_cast<lv_obj_t *>(lv_event_get_target(ev));
            if (!self || !obj) return;
            const size_t idx = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(obj)));
            if (idx < self->entries_.size()) {
                self->long_press_consumed_ = true;
                self->open_action_modal(self->entries_[idx]);
            }
        }, LV_EVENT_LONG_PRESSED, this);
        lv_obj_add_event_cb(row, [](lv_event_t *ev) {
            auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(ev));
            if (!self) return;
            if (self->long_press_consumed_) {
                self->long_press_consumed_ = false;
                return;
            }
            if (!Display::get_instance().is_click_allowed()) return;
            auto *obj = static_cast<lv_obj_t *>(lv_event_get_target(ev));
            if (!obj) return;
            const size_t idx = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(obj)));
            if (idx < self->entries_.size()) {
                const Entry chosen = self->entries_[idx];
                self->open_entry(chosen);
            }
        }, LV_EVENT_SHORT_CLICKED, this);
    }
}

void ScreenFiles::open_entry(const Entry &e)
{
    if (!storage::sd_ready()) {
        if (dir_info_) lv_label_set_text(dir_info_, storage::sd_unavailable_message());
        return;
    }
    switch (e.kind) {
    case FileKind::Dir:
        load_dir(e.full_path);
        break;
    case FileKind::Image:
        open_photo(e.full_path, e.name);
        break;
    case FileKind::VideoMjpg:
    case FileKind::VideoMp4:
        open_video(e.full_path, e.name);
        break;
    case FileKind::Audio:
        open_audio(e.full_path, e.name, false);
        break;
    case FileKind::Text:
        open_text(e.full_path, e.name);
        break;
    default:
        break;
    }
}

void ScreenFiles::open_photo(const std::string &path, const std::string &name)
{
    close_media();
    set_view(View::Photo);
    if (media_title_) lv_label_set_text(media_title_, "正在读取照片");
    if (media_hud_) lv_obj_remove_flag(media_hud_, LV_OBJ_FLAG_HIDDEN);
    const auto generation = media_request_;
    const uint32_t request = generation->load();
    if (!Display::get_instance().send_storage_task([this, path, name, generation, request]() {
        if (generation->load() != request) return;
        auto *buffer = static_cast<uint16_t *>(heap_caps_aligned_alloc(64, 360 * 360 * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
        const std::shared_ptr<uint16_t> pixels(buffer, heap_caps_free);
        int w = 0, h = 0;
        const bool ok = buffer && hw_jpeg::decode_file_to_rgb565(path.c_str(), kMaxPhotoBytes, buffer, 360, 360, &w, &h, true);
        Display::get_instance().send_display_task([this, name, generation, request, pixels, ok, w, h]() {
            if (generation->load() != request) return;
            if (!ok) {
                if (media_title_) lv_label_set_text(media_title_, storage::sd_ready() ? "无法读取照片" : storage::sd_unavailable_message());
                return;
            }
            photo_pixels_ = pixels;
            frame_dsc_ = {};
            frame_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
            frame_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
            frame_dsc_.header.w = static_cast<uint32_t>(w);
            frame_dsc_.header.h = static_cast<uint32_t>(h);
            frame_dsc_.header.stride = static_cast<uint32_t>(w * 2);
            frame_dsc_.data_size = static_cast<uint32_t>(w * h * 2);
            frame_dsc_.data = reinterpret_cast<const uint8_t *>(pixels.get());
            lv_image_set_src(media_img_, &frame_dsc_);
            lv_obj_center(media_img_);
            if (media_title_) {
                const auto clean = watch_ui::sanitize_text(name, &font_ui_14);
                lv_label_set_text(media_title_, clean.c_str());
            }
        });
    })) {
        if (media_title_) lv_label_set_text(media_title_, "无法读取照片");
    }
}

void ScreenFiles::open_action_modal(const Entry &e)
{
    selected_entry_ = e;
    has_selected_entry_ = true;
    if (action_title_) {
        const std::string clean = watch_ui::sanitize_text(e.name, &font_ui_14);
        lv_label_set_text(action_title_, clean.empty() ? "文件" : clean.c_str());
    }
    if (action_sub_) {
        const std::string sub = (e.kind == FileKind::Dir) ? "文件夹" : format_size(e.size_bytes);
        lv_label_set_text(action_sub_, sub.c_str());
    }
    if (confirm_modal_) lv_obj_add_flag(confirm_modal_, LV_OBJ_FLAG_HIDDEN);
    if (rename_modal_) lv_obj_add_flag(rename_modal_, LV_OBJ_FLAG_HIDDEN);
    if (action_modal_) {
        lv_obj_remove_flag(action_modal_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(action_modal_);
        watch_ui::slide_in_y(lv_obj_get_child(action_modal_, 0), 10, 125);
    }
}

void ScreenFiles::close_action_modals()
{
    has_selected_entry_ = false;
    if (action_modal_) lv_obj_add_flag(action_modal_, LV_OBJ_FLAG_HIDDEN);
    if (confirm_modal_) lv_obj_add_flag(confirm_modal_, LV_OBJ_FLAG_HIDDEN);
    if (rename_modal_) lv_obj_add_flag(rename_modal_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenFiles::open_delete_confirm()
{
    if (!has_selected_entry_ || !confirm_modal_) return;
    if (confirm_title_) {
        lv_label_set_text(confirm_title_, selected_entry_.kind == FileKind::Dir ? "确认删除文件夹?" : "确认删除文件?");
    }
    if (confirm_sub_) {
        const std::string clean = watch_ui::sanitize_text(selected_entry_.name, &font_ui_14);
        std::string msg = clean.empty() ? selected_entry_.name : clean;
        if (selected_entry_.kind == FileKind::Dir) {
            msg += "\n将同时删除目录内全部内容";
        }
        lv_label_set_text(confirm_sub_, msg.c_str());
    }
    lv_obj_remove_flag(confirm_modal_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(confirm_modal_);
    watch_ui::slide_in_y(lv_obj_get_child(confirm_modal_, 0), 10, 125);
}

void ScreenFiles::execute_delete_selected()
{
    if (!has_selected_entry_) {
        close_action_modals();
        return;
    }
    const Entry victim = selected_entry_;
    const std::string reload_dir = current_dir_;
    const auto generation = dir_request_;
    const auto request = generation->load();
    close_action_modals();
    if (dir_info_) lv_label_set_text(dir_info_, "正在删除...");
    if (!Display::get_instance().send_storage_task([this, victim, reload_dir, generation, request]() {
        if (generation->load() != request) return;
        storage::SdAccess sd;
        std::string err;
        if (!sd) err = storage::sd_unavailable_message();
        else if (victim.card_generation != storage::sd_generation()) err = "SD 卡已更换，请刷新";
        else if (generation->load() == request) {
            storage::delete_user_path(victim.full_path, err, victim.kind == FileKind::Dir);
        }
        Display::get_instance().send_display_task([this, err, reload_dir, generation, request]() {
            if (generation->load() != request || !is_active_.load() || view_ != View::Browser) return;
            if (err.empty()) load_dir(reload_dir);
            else if (dir_info_) lv_label_set_text(dir_info_, err.c_str());
        });
    }) && dir_info_) {
        lv_label_set_text(dir_info_, "文件管理忙，请重试");
    }
}

void ScreenFiles::update_rename_display()
{
    if (!rename_field_lbl_) return;
    if (rename_text_.empty()) {
        lv_label_set_text(rename_field_lbl_, "输入新名称...");
        lv_obj_set_style_text_color(rename_field_lbl_, col(kSub), 0);
    } else {
        const std::string clean = watch_ui::sanitize_text(rename_text_, &font_ui_14);
        lv_label_set_text(rename_field_lbl_, clean.c_str());
        lv_obj_set_style_text_color(rename_field_lbl_, col(kText), 0);
    }
}

void ScreenFiles::open_rename_modal()
{
    if (!has_selected_entry_ || !rename_modal_) return;
    rename_text_ = selected_entry_.name;
    rename_kb_.restyle();
    rename_kb_.set_mode(watch_ui::RoundKeyboard::Mode::Lower, true);
    update_rename_display();
    if (rename_hint_) lv_label_set_text(rename_hint_, "输入新名称后点确认");
    lv_obj_remove_flag(rename_modal_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(rename_modal_);
    watch_ui::slide_in_y(lv_obj_get_child(rename_modal_, 0), 10, 125);
}

void ScreenFiles::execute_rename_selected(const std::string &new_name)
{
    if (!has_selected_entry_) {
        close_action_modals();
        return;
    }
    if (!is_valid_rename_target(new_name)) {
        if (rename_hint_) lv_label_set_text(rename_hint_, "名称无效，不能含 / : * ?");
        return;
    }
    if (new_name == selected_entry_.name) {
        close_action_modals();
        return;
    }
    const Entry target = selected_entry_;
    const std::string reload_dir = current_dir_;
    const auto generation = dir_request_;
    const auto request = generation->load();
    close_action_modals();
    if (dir_info_) lv_label_set_text(dir_info_, "正在重命名...");
    if (!Display::get_instance().send_storage_task([this, target, new_name, reload_dir, generation, request]() {
        if (generation->load() != request) return;
        storage::SdAccess sd;
        std::string err;
        if (!sd) err = storage::sd_unavailable_message();
        else if (target.card_generation != storage::sd_generation()) err = "SD 卡已更换，请刷新";
        else if (generation->load() == request) {
            storage::rename_user_path(target.full_path, new_name, err);
        }
        Display::get_instance().send_display_task([this, err, reload_dir, generation, request]() {
            if (generation->load() != request || !is_active_.load() || view_ != View::Browser) return;
            if (err.empty()) load_dir(reload_dir);
            else if (dir_info_) lv_label_set_text(dir_info_, err.c_str());
        });
    }) && dir_info_) {
        lv_label_set_text(dir_info_, "文件管理忙，请重试");
    }
}

void ScreenFiles::toggle_video_pause()
{
    if (view_ != View::Video || !video_player_) return;
    video_paused_ = !video_paused_;
    video_player_->set_paused(video_paused_);
    if (media_play_lbl_) {
        lv_label_set_text(media_play_lbl_, video_paused_ ? WI_PLAY : WI_PAUSE);
    }
    if (media_vid_time_ && video_paused_) {
        lv_label_set_text(media_vid_time_, "已暂停");
    }
}

void ScreenFiles::toggle_video_fit()
{
    video_fit_mode_ = (video_effective_fit_ == media_decoder::FitMode::FillCircle)
                          ? media_decoder::FitMode::Centered
                          : media_decoder::FitMode::FillCircle;
    video_effective_fit_ = video_fit_mode_;
    if (video_player_) {
        video_player_->set_fit_mode(video_fit_mode_);
    }
}

void ScreenFiles::open_video(const std::string &path, const std::string &name)
{
    close_media();
    video_paused_ = false;
    video_fit_mode_ = media_decoder::FitMode::Auto;
    video_effective_fit_ = media_decoder::FitMode::Centered;
    if (media_play_lbl_) lv_label_set_text(media_play_lbl_, WI_PAUSE);
    if (media_vid_bar_) lv_bar_set_value(media_vid_bar_, 0, LV_ANIM_OFF);
    if (media_vid_time_) lv_label_set_text(media_vid_time_, "加载中...");
    if (media_title_) {
        const std::string clean = watch_ui::sanitize_text(name, &font_ui_14);
        lv_label_set_text(media_title_, clean.empty() ? "视频" : clean.c_str());
    }
    if (media_hud_) lv_obj_remove_flag(media_hud_, LV_OBJ_FLAG_HIDDEN);
    set_view(View::Video);

    auto player = std::make_shared<media_decoder::VideoPlayer>(path);
    video_player_ = player;
    const std::weak_ptr<media_decoder::VideoPlayer> weak = player;

    auto on_frame = [this, weak](const media_decoder::VideoFrameInfo &info) {
        Display::get_instance().send_display_task([this, weak, info]() {
            auto owner = weak.lock();
            if (!owner || !is_active_.load(std::memory_order_acquire) || video_player_ != owner || view_ != View::Video) return;
            video_effective_fit_ = info.effective_fit;
            const bool first = !video_pixels_;
            const bool geometry_changed = first || frame_dsc_.header.w != static_cast<uint32_t>(info.width) ||
                                          frame_dsc_.header.h != static_cast<uint32_t>(info.height);
            lv_image_cache_drop(&frame_dsc_);
            auto previous = std::exchange(video_pixels_, info.pixels);
            if (geometry_changed) {
                frame_dsc_ = {};
                frame_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
                frame_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
                frame_dsc_.header.w = static_cast<uint32_t>(info.width);
                frame_dsc_.header.h = static_cast<uint32_t>(info.height);
                frame_dsc_.header.stride = static_cast<uint32_t>(info.width * 2);
                frame_dsc_.data_size = static_cast<uint32_t>(info.width * info.height * 2);
                frame_dsc_.data = reinterpret_cast<const uint8_t *>(video_pixels_.get());
                lv_obj_set_size(media_img_, info.width, info.height);
                lv_obj_center(media_img_);
                lv_image_set_src(media_img_, &frame_dsc_);
            } else {
                frame_dsc_.data = reinterpret_cast<const uint8_t *>(video_pixels_.get());
                lv_obj_invalidate(media_img_);
            }
            if (media_vid_bar_) lv_bar_set_value(media_vid_bar_, info.progress_pct, LV_ANIM_OFF);
            if (media_vid_time_ && !video_paused_) {
                char buf[36];
                const uint32_t cur_s = info.pts_ms / 1000U;
                const uint32_t dur_s = info.duration_ms / 1000U;
                if (dur_s > 0) {
                    snprintf(buf, sizeof(buf), "%02lu:%02lu / %02lu:%02lu",
                             static_cast<unsigned long>(cur_s / 60U), static_cast<unsigned long>(cur_s % 60U),
                             static_cast<unsigned long>(dur_s / 60U), static_cast<unsigned long>(dur_s % 60U));
                } else {
                    snprintf(buf, sizeof(buf), "%02lu:%02lu",
                             static_cast<unsigned long>(cur_s / 60U), static_cast<unsigned long>(cur_s % 60U));
                }
                if (strcmp(lv_label_get_text(media_vid_time_), buf) != 0) lv_label_set_text(media_vid_time_, buf);
            }
        });
    };

    auto on_error = [this, weak, path, name](const std::string &err) {
        Display::get_instance().send_display_task([this, weak, path, name, err]() {
            auto owner = weak.lock();
            if (!owner || !is_active_.load(std::memory_order_acquire) || video_player_ != owner || view_ != View::Video) return;
            if (err == "MP4 无视频轨") {
                open_audio(path, name, true);
                return;
            }
            if (media_title_) lv_label_set_text(media_title_, !storage::sd_ready() ? storage::sd_unavailable_message() :
                                                (err.empty() ? "无法播放视频" : err.c_str()));
            if (media_vid_time_) lv_label_set_text(media_vid_time_, "播放失败");
            if (media_hud_) lv_obj_remove_flag(media_hud_, LV_OBJ_FLAG_HIDDEN);
        });
    };

    if (!player->start(video_fit_mode_, std::move(on_frame), std::move(on_error))) {
        video_player_.reset();
        if (media_title_) lv_label_set_text(media_title_, "视频解码启动失败");
    }
}

void ScreenFiles::refresh_audio_status()
{
    GeneralServices::get_playback_status([this](const GeneralServices::PlaybackStatus &status) {
        if (view_ != View::Audio || !is_active_.load(std::memory_order_acquire)) return;
        const bool current = status.url == audio_url_;
        const uint32_t elapsed = current ? status.elapsed_ms : 0;
        const char *icon = current && status.state == "Playing" ? WI_PAUSE : WI_PLAY;
        if (strcmp(lv_label_get_text(audio_play_lbl_), icon) != 0) lv_label_set_text(audio_play_lbl_, icon);
        const auto duration = audio_duration_ms_;
        char text[40];
        if (duration != 0) {
            snprintf(text, sizeof(text), "%02lu:%02lu / %02lu:%02lu",
                     static_cast<unsigned long>(elapsed / 60000), static_cast<unsigned long>(elapsed / 1000 % 60),
                     static_cast<unsigned long>(duration / 60000), static_cast<unsigned long>(duration / 1000 % 60));
        } else {
            snprintf(text, sizeof(text), "%02lu:%02lu / --:--", static_cast<unsigned long>(elapsed / 60000),
                     static_cast<unsigned long>(elapsed / 1000 % 60));
        }
        if (strcmp(lv_label_get_text(audio_sub_), text) != 0) lv_label_set_text(audio_sub_, text);
        lv_bar_set_value(audio_progress_, duration == 0 ? 0 :
                         (static_cast<uint64_t>(std::min(elapsed, duration)) * 1000) / duration, LV_ANIM_OFF);
        const auto *input = lv_indev_get_next(nullptr);
        if (input == nullptr || lv_indev_get_state(input) == LV_INDEV_STATE_RELEASED) {
            const int volume = GeneralServices::get_instance().user_volume(lv_slider_get_value(audio_vol_slider_));
            lv_slider_set_value(audio_vol_slider_, volume, LV_ANIM_OFF);
        }
    });
}

void ScreenFiles::toggle_audio()
{
    const auto url = audio_url_;
    GeneralServices::get_playback_status([this, url](const GeneralServices::PlaybackStatus &status) {
        if (view_ != View::Audio || audio_url_ != url || !is_active_.load(std::memory_order_acquire) ||
                !watch_audio::can_start_music()) return;
        if (status.url == url && status.state == "Playing") {
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::Pause);
        } else if (status.url == url && status.state == "Paused") {
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::Resume);
        } else if (status.url != url || status.state != "Starting") {
            AudioHelper::PlayUrlConfig cfg{};
            cfg.interrupt = true;
            AudioPlaybackHelper::call_function_async(
                AudioPlaybackHelper::FunctionId::Play, url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
        }
    });
}

void ScreenFiles::open_audio(const std::string &path, const std::string &name, bool)
{
    close_media();
    const auto url = sd_path_to_file_url(path);
    if (audio_url_ != url) {
        audio_url_ = url;
        audio_duration_ms_ = 0;
        lv_label_set_text(audio_sub_, "00:00 / --:--");
        lv_bar_set_value(audio_progress_, 0, LV_ANIM_OFF);
    }
    const std::string title = watch_ui::sanitize_text(name, &font_ui_20);
    lv_label_set_text(audio_title_, title.empty() ? "音频" : title.c_str());
    lv_slider_set_value(audio_vol_slider_, GeneralServices::get_instance().user_volume(0), LV_ANIM_OFF);
    set_view(View::Audio);
    GeneralServices::get_playback_status([this, url](const GeneralServices::PlaybackStatus &status) {
        if (view_ != View::Audio || audio_url_ != url || !is_active_.load(std::memory_order_acquire) ||
                !watch_audio::can_start_music()) return;
        if (status.url != url || status.state == "Idle") {
            AudioHelper::PlayUrlConfig cfg{};
            cfg.interrupt = true;
            AudioPlaybackHelper::call_function_async(
                AudioPlaybackHelper::FunctionId::Play, url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
        }
        refresh_audio_status();
    });
    GeneralServices::get_instance().read_track_duration(url, [this, url](uint32_t duration) {
        if (audio_url_ == url) audio_duration_ms_ = duration;
    });
    audio_timer_ = lv_timer_create([](lv_timer_t *timer) {
        static_cast<ScreenFiles *>(lv_timer_get_user_data(timer))->refresh_audio_status();
    }, 500, this);
}

void ScreenFiles::open_text(const std::string &path, const std::string &name)
{
    close_media();
    storage::SdAccess sd;
    FILE *fp = sd ? fopen(path.c_str(), "rb") : nullptr;
    std::string content;
    bool read_ok = false;
    if (fp) {
        char buf[512];
        size_t r = 0;
        while ((r = fread(buf, 1, sizeof(buf), fp)) > 0) {
            content.append(buf, r);
            if (content.size() >= 3072) break;
        }
        read_ok = !ferror(fp);
        fclose(fp);
    }
    if (text_title_) {
        const std::string clean = watch_ui::sanitize_text(name, &font_ui_20);
        lv_label_set_text(text_title_, clean.c_str());
    }
    if (text_body_) {
        const std::string clean = watch_ui::sanitize_text(content, &font_ui_14);
        lv_label_set_text(text_body_, read_ok ? (clean.empty() ? "(空文档)" : clean.c_str()) :
                          (storage::sd_ready() ? "无法读取" : storage::sd_unavailable_message()));
    }
    set_view(View::Text);
}

bool ScreenFiles::owns_drag_at(const lv_point_t &point) const
{
    if (rename_modal_ && !lv_obj_has_flag(rename_modal_, LV_OBJ_FLAG_HIDDEN)) return true;
    return view_ == View::Audio && audio_vol_slider_ && lv_obj_hit_test(audio_vol_slider_, &point);
}

void ScreenFiles::on_storage_changed()
{
    if (!is_active_.load()) return;
    close_action_modals();
    close_media();
    set_view(View::Browser);
    load_dir("/sdcard");
}

bool ScreenFiles::on_enter(const std::string &, const std::string &action)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    close_action_modals();
    set_view(View::Browser);
    if (root_) watch_ui::apply_screen_bg(root_);
    load_dir("/sdcard");
    lv_screen_load(root_);
    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl), false,
        "Failed to activate LVGL display source"
    );
    return true;
}

bool ScreenFiles::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    cancel_dir_load();
    close_action_modals();
    close_media();
    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }
    return true;
}
