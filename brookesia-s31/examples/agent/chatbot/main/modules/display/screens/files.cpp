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

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/storage/storage_manager.hpp"
#include "src/misc/cache/instance/lv_image_cache.h"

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

constexpr size_t kMjpgChunkBuf = 64 * 1024;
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

}  // namespace

struct ScreenFiles::MjpgStream {
    explicit MjpgStream(std::string filename) : path(std::move(filename)) {}
    ~MjpgStream()
    {
        if (file) fclose(file);
        heap_caps_free(jpeg);
        for (auto *pixels : frames) heap_caps_free(pixels);
    }

    int read_byte()
    {
        if (read_pos == read_size) {
            read_size = fread(block.data(), 1, block.size(), file);
            read_pos = 0;
            if (read_size == 0) return EOF;
        }
        return block[read_pos++];
    }

    size_t read_frame()
    {
        size_t size = 0;
        auto next = [&]() {
            if (size == kMjpgChunkBuf) return EOF;
            const int c = read_byte();
            if (c != EOF) jpeg[size++] = static_cast<uint8_t>(c);
            return c;
        };

        int first = next();
        if (first == EOF && have_frame && !ferror(file) && fseek(file, 0, SEEK_SET) == 0) {
            read_pos = read_size = 0;
            first = next();
        }
        if (first != 0xff || next() != 0xd8) return 0;

        bool entropy = false;
        for (;;) {
            int marker = next();
            if (marker == EOF) return 0;
            if (marker != 0xff) {
                if (!entropy) return 0;
                continue;
            }
            do {
                marker = next();
            } while (marker == 0xff);
            if (marker == EOF || marker == 0xd8) return 0;
            if (marker == 0xd9) {
                have_frame = true;
                return size;
            }
            if (entropy && (marker == 0x00 || (marker >= 0xd0 && marker <= 0xd7))) continue;
            const int hi = next();
            const int lo = next();
            if (hi == EOF || lo == EOF) return 0;
            const int length = (hi << 8) | lo;
            if (length < 2) return 0;
            for (int i = 2; i < length; ++i) {
                if (next() == EOF) return 0;
            }
            entropy = marker == 0xda;
        }
    }

    const std::string path;
    FILE *file = nullptr;
    storage::SdAccess sd{false};
    uint8_t *jpeg = nullptr;
    std::array<uint16_t *, 2> frames{};
    std::array<uint8_t, 4096> block{};
    size_t read_pos = 0;
    size_t read_size = 0;
    bool have_frame = false;
    unsigned display_index = 1;
    std::atomic<bool> pending{false};
    std::atomic<bool> canceled{false};
};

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
    return view_ != View::Browser || current_dir_ != "/sdcard";
}

void ScreenFiles::handle_back()
{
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

    /* ---- 2. Photo / Video Media View ---- */
    media_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(media_view_);
    lv_obj_set_size(media_view_, 360, 360);
    lv_obj_set_style_bg_color(media_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(media_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(media_view_, LV_OBJ_FLAG_SCROLLABLE);

    media_img_ = lv_image_create(media_view_);
    lv_obj_set_pos(media_img_, 0, 0);
    lv_obj_set_size(media_img_, 360, 360);
    lv_obj_add_flag(media_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(media_img_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->view_ == View::Video) {
            self->mjpg_paused_ = !self->mjpg_paused_;
        }
        if (self->media_hud_) {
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
    lv_obj_set_style_bg_opa(media_title_, 170, 0);
    lv_obj_set_style_radius(media_title_, 12, 0);
    lv_obj_set_style_pad_hor(media_title_, 12, 0);
    lv_obj_set_style_pad_ver(media_title_, 4, 0);
    lv_obj_align(media_title_, LV_ALIGN_TOP_MID, 0, 22);

    make_circle_btn(media_hud_, 152, 282, 56, WI_BACK, 0x1C1C22, kText, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(e))) self->handle_back();
    }, this);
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
}

void ScreenFiles::destroy_ui()
{
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = browser_view_ = dir_title_ = dir_info_ = file_list_ = nullptr;
    media_view_ = media_img_ = media_hud_ = media_title_ = nullptr;
    audio_view_ = audio_title_ = audio_sub_ = audio_play_lbl_ = audio_vol_slider_ = audio_progress_ = nullptr;
    text_view_ = text_title_ = text_body_ = nullptr;
}

void ScreenFiles::set_view(View v)
{
    view_ = v;
    auto vis = [](lv_obj_t *o, bool on) {
        if (!o) return;
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    vis(browser_view_, v == View::Browser);
    vis(media_view_, v == View::Photo || v == View::Video);
    vis(audio_view_, v == View::Audio);
    vis(text_view_, v == View::Text);
}

void ScreenFiles::close_media()
{
    ++*media_request_;
    if (mjpg_timer_) {
        lv_timer_delete(mjpg_timer_);
        mjpg_timer_ = nullptr;
    }
    if (mjpg_stream_) {
        mjpg_stream_->canceled.store(true);
        if (media_img_) lv_image_set_src(media_img_, nullptr);
        lv_image_cache_drop(&frame_dsc_);
        mjpg_stream_.reset();
    }
    if (photo_pixels_) {
        if (media_img_) lv_image_set_src(media_img_, nullptr);
        lv_image_cache_drop(&frame_dsc_);
        photo_pixels_.reset();
    }
    if (audio_timer_) {
        lv_timer_delete(audio_timer_);
        audio_timer_ = nullptr;
    }
    mjpg_paused_ = false;
}

void ScreenFiles::load_dir(const std::string &dir_path)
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

    if (file_list_) lv_obj_clean(file_list_);

    if (dir_info_) lv_label_set_text(dir_info_, "正在读取");
    auto generation = dir_request_;
    const uint32_t request = generation->load();
    if (!Display::get_instance().send_storage_task([this, dir_path, generation, request]() {
        if (generation->load() != request) return;
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            Display::get_instance().send_display_task([this, generation, request]() {
                if (generation->load() == request && dir_info_) lv_label_set_text(dir_info_, "未检测到SD卡");
            });
            return;
        }
        std::vector<Entry> entries;
        DIR *dir = opendir(dir_path.c_str());
        if (dir) {
            while (struct dirent *ent = readdir(dir)) {
                if (generation->load() != request) break;
                if (ent->d_name[0] == '.' || ends_with_ci(ent->d_name, ".part")) continue;
                Entry e{};
                e.name = ent->d_name;
                e.full_path = dir_path + "/" + e.name;
                struct stat st{};
                if (stat(e.full_path.c_str(), &st) == 0) {
                    if (S_ISDIR(st.st_mode)) {
                        e.kind = FileKind::Dir;
                    } else {
                        e.size_bytes = static_cast<uint64_t>(st.st_size);
                        if (ends_with_ci(e.name.c_str(), ".mp3") || ends_with_ci(e.name.c_str(), ".wav") ||
                            ends_with_ci(e.name.c_str(), ".flac") || ends_with_ci(e.name.c_str(), ".aac") ||
                            ends_with_ci(e.name.c_str(), ".ogg") || ends_with_ci(e.name.c_str(), ".m4a")) {
                            e.kind = FileKind::Audio;
                        } else if (ends_with_ci(e.name.c_str(), ".jpg") || ends_with_ci(e.name.c_str(), ".jpeg")) {
                            e.kind = FileKind::Image;
                        } else if (ends_with_ci(e.name.c_str(), ".mjpg") || ends_with_ci(e.name.c_str(), ".mjpeg")) {
                            e.kind = FileKind::VideoMjpg;
                        } else if (ends_with_ci(e.name.c_str(), ".mp4")) {
                            e.kind = FileKind::VideoMp4;
                        } else if (ends_with_ci(e.name.c_str(), ".txt") || ends_with_ci(e.name.c_str(), ".log") ||
                                   ends_with_ci(e.name.c_str(), ".json") || ends_with_ci(e.name.c_str(), ".md")) {
                            e.kind = FileKind::Text;
                        } else {
                            e.kind = FileKind::Other;
                        }
                    }
                    entries.push_back(std::move(e));
                    if (entries.size() >= 64) break;
                }
            }
            closedir(dir);
        }

        std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
            if ((a.kind == FileKind::Dir) != (b.kind == FileKind::Dir)) {
                return a.kind == FileKind::Dir;
            }
            return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
        });


        if (generation->load() != request) return;
        const auto free_kb = storage::free_kb();
        const bool opened = dir != nullptr;
        Display::get_instance().send_display_task(
            [this, generation, request, opened, entries = std::move(entries), free_kb]() mutable {
                if (generation->load() != request) return;
                if (!opened) {
                    if (dir_info_) lv_label_set_text(dir_info_, "无法读取");
                    return;
                }
                entries_ = std::move(entries);
                if (dir_info_) {
                    char buf[48];
                    const double gb = static_cast<double>(free_kb) / (1024.0 * 1024.0);
                    snprintf(buf, sizeof(buf), "%u 项 / 可用 %.1fGB", static_cast<unsigned>(entries_.size()), gb);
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
            disc_col = 0x38BDF8; ico_str = WI_PICTURES; sub_str = "图片 / " + format_size(e.size_bytes); break;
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

        lv_obj_t *gl = lv_label_create(badge);
        lv_obj_set_style_text_font(gl, &font_icons, 0);
        lv_obj_set_style_text_color(gl, lv_color_white(), 0);
        lv_label_set_text(gl, ico_str);
        lv_obj_center(gl);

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
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenFiles *>(lv_event_get_user_data(ev));
            auto *obj = static_cast<lv_obj_t *>(lv_event_get_target(ev));
            if (!self || !obj) return;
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
    switch (e.kind) {
    case FileKind::Dir:
        load_dir(e.full_path);
        break;
    case FileKind::Image:
        open_photo(e.full_path, e.name);
        break;
    case FileKind::VideoMjpg:
        open_mjpg(e.full_path, e.name);
        break;
    case FileKind::Audio:
        open_audio(e.full_path, e.name, false);
        break;
    case FileKind::VideoMp4:
        open_audio(e.full_path, e.name, true);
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
        const bool ok = buffer && hw_jpeg::decode_file_to_rgb565(path.c_str(), kMaxPhotoBytes, buffer, 360, 360, &w, &h);
        Display::get_instance().send_display_task([this, name, generation, request, pixels, ok, w, h]() {
            if (generation->load() != request) return;
            if (!ok) {
                if (media_title_) lv_label_set_text(media_title_, "无法读取照片");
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

void ScreenFiles::step_mjpg_frame()
{
    const auto stream = mjpg_stream_;
    if (!stream || stream->pending.exchange(true)) return;
    const unsigned output = 1 - stream->display_index;
    if (!Display::get_instance().send_storage_task([this, stream, output]() {
        if (stream->canceled.load()) return;
        if (!stream->file) {
            stream->sd = storage::SdAccess();
            if (stream->sd) stream->file = fopen(stream->path.c_str(), "rb");
        }
        if (!stream->jpeg) {
            stream->jpeg = static_cast<uint8_t *>(heap_caps_malloc(kMjpgChunkBuf, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        }
        auto &pixels = stream->frames[output];
        if (!pixels) {
            pixels = static_cast<uint16_t *>(heap_caps_aligned_alloc(64, 360 * 360 * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
        }
        const size_t size = stream->file && stream->jpeg && pixels ? stream->read_frame() : 0;
        int w = 0;
        int h = 0;
        const bool ok = size > 0 && !stream->canceled.load() &&
                        hw_jpeg::decode_to_rgb565(stream->jpeg, size, pixels, 360, 360, &w, &h) && w > 0 && h > 0;
        if (!Display::get_instance().send_display_task([this, stream, output, ok, w, h]() {
            if (stream->canceled.load()) return;
            stream->pending.store(false);
            if (!ok) {
                if (mjpg_timer_) lv_timer_pause(mjpg_timer_);
                if (media_title_) lv_label_set_text(media_title_, "无法读取录像");
                if (media_hud_) lv_obj_remove_flag(media_hud_, LV_OBJ_FLAG_HIDDEN);
                return;
            }
            stream->display_index = output;
            lv_image_cache_drop(&frame_dsc_);
            frame_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
            frame_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
            frame_dsc_.header.w = static_cast<uint32_t>(w);
            frame_dsc_.header.h = static_cast<uint32_t>(h);
            frame_dsc_.header.stride = static_cast<uint32_t>(w * 2);
            frame_dsc_.data_size = static_cast<uint32_t>(w * h * 2);
            frame_dsc_.data = reinterpret_cast<const uint8_t *>(stream->frames[output]);
            lv_image_set_src(media_img_, &frame_dsc_);
            lv_obj_invalidate(media_img_);
        })) {
            stream->pending.store(false);
        }
    })) {
        stream->pending.store(false);
    }
}

void ScreenFiles::open_mjpg(const std::string &path, const std::string &name)
{
    close_media();
    mjpg_stream_ = std::make_shared<MjpgStream>(path);
    if (media_title_) {
        const std::string clean = watch_ui::sanitize_text(name, &font_ui_14);
        lv_label_set_text(media_title_, clean.c_str());
    }
    if (media_hud_) lv_obj_remove_flag(media_hud_, LV_OBJ_FLAG_HIDDEN);
    set_view(View::Video);
    mjpg_timer_ = lv_timer_create([](lv_timer_t *t) {
        auto *self = static_cast<ScreenFiles *>(lv_timer_get_user_data(t));
        if (self && self->is_active_.load(std::memory_order_acquire) &&
            self->view_ == View::Video && !self->mjpg_paused_) {
            self->step_mjpg_frame();
        }
    }, 66, this);
    step_mjpg_frame();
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
        if (view_ != View::Audio || audio_url_ != url || !is_active_.load(std::memory_order_acquire)) return;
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
        if (view_ != View::Audio || audio_url_ != url || !is_active_.load(std::memory_order_acquire)) return;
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
    if (fp) {
        char buf[512];
        size_t r = 0;
        while ((r = fread(buf, 1, sizeof(buf), fp)) > 0) {
            content.append(buf, r);
            if (content.size() >= 3072) break;
        }
        fclose(fp);
    }
    if (text_title_) {
        const std::string clean = watch_ui::sanitize_text(name, &font_ui_20);
        lv_label_set_text(text_title_, clean.c_str());
    }
    if (text_body_) {
        const std::string clean = watch_ui::sanitize_text(content, &font_ui_14);
        lv_label_set_text(text_body_, !clean.empty() ? clean.c_str() : "(空文档)");
    }
    set_view(View::Text);
}

bool ScreenFiles::owns_drag_at(const lv_point_t &point) const
{
    return view_ == View::Audio && audio_vol_slider_ && lv_obj_hit_test(audio_vol_slider_, &point);
}

void ScreenFiles::on_storage_changed()
{
    if (!is_active_.load()) return;
    close_media();
    set_view(View::Browser);
    load_dir("/sdcard");
}

bool ScreenFiles::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    set_view(View::Browser);
    if (root_) watch_ui::apply_screen_bg(root_);
    load_dir("/sdcard");
    lv_screen_load(root_);
    watch_ui::slide_in_x(panel_, 24, 150);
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
    close_media();
    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }
    return true;
}
