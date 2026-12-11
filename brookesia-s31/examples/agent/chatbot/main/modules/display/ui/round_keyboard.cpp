/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "round_keyboard.hpp"

#include <cstring>
#include "modules/display/display.hpp"
#include "modules/display/screens/common.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;

namespace watch_ui {
namespace {

constexpr int kScreenW = 360;
constexpr int kContainerH = 196;

/* Split Alphabetical & Symbols: max 5 keys per row -> 52x36 px big keys, 5px gap (280px wide, r <= 167). */
constexpr const char *kLowerPages[2][3] = {
    {"abcde", "fghij", "klm"},
    {"nopqr", "stuvw", "xyz"},
};
constexpr const char *kUpperPages[2][3] = {
    {"ABCDE", "FGHIJ", "KLM"},
    {"NOPQR", "STUVW", "XYZ"},
};
constexpr const char *kSymPages[2][3] = {
    {"!@#$%", "^&*()", "-_=+."},
    {"/?:;,", "'\"~`\\", "[]{}<>"},
};
constexpr const char *kDigitRows[3] = {"123", "456", "789"};
constexpr const char *kModeLabels[4] = {"123", "abc", "ABC", "#+="};

lv_obj_t *make_key_btn(lv_obj_t *parent, int x, int y, int w, int h, int radius,
                       uint32_t bg, uint32_t bg_press, uint32_t fg,
                       const char *txt, const lv_font_t *font, lv_obj_t **lbl_out = nullptr)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, radius, 0);
    lv_obj_set_style_bg_color(btn, lv_col(bg), 0);
    lv_obj_set_style_bg_color(btn, lv_col(bg_press), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, lv_col(fg), 0);
    lv_label_set_text(lbl, txt);
    lv_obj_center(lbl);
    if (lbl_out) *lbl_out = lbl;
    return btn;
}

} // namespace

void RoundKeyboard::create(lv_obj_t *parent, int y_top, const char *confirm_text, Callbacks cbs)
{
    destroy();
    parent_ = parent;
    y_top_ = y_top;
    confirm_text_ = (confirm_text && confirm_text[0]) ? confirm_text : "确认";
    cbs_ = std::move(cbs);
    mode_ = Mode::Lower;
    page_ = 0;

    if (!parent_) return;
    const auto &t = theme();

    container_ = lv_obj_create(parent_);
    lv_obj_remove_style_all(container_);
    lv_obj_set_pos(container_, 0, y_top_);
    lv_obj_set_size(container_, kScreenW, kContainerH);
    lv_obj_remove_flag(container_, LV_OBJ_FLAG_SCROLLABLE);

    /* Mode Selector Row: y=0..28, 4 pills x 56px + 3x6px gap = 242px (x=59..301, r <= 137) */
    const int pill_w = 56;
    const int pill_gap = 6;
    const int pill_x0 = (kScreenW - (4 * pill_w + 3 * pill_gap)) / 2;
    for (int i = 0; i < 4; ++i) {
        lv_obj_t *b = make_key_btn(container_, pill_x0 + i * (pill_w + pill_gap), 0, pill_w, 28, 14,
                                   t.surface, t.surface_press, t.text_sub, kModeLabels[i], &font_ui_14,
                                   &mode_lbls_[i]);
        lv_obj_set_user_data(b, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
        lv_obj_add_event_cb(b, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<RoundKeyboard *>(lv_event_get_user_data(e));
            auto *btn = lv_event_get_current_target_obj(e);
            if (!self || !btn) return;
            const auto idx = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(btn)));
            const auto next = static_cast<Mode>(idx & 3);
            if (self->mode_ == next && next != Mode::Digits) {
                self->page_ ^= 1;
                self->rebuild_keys();
            } else {
                self->set_mode(next, true);
            }
        }, LV_EVENT_CLICKED, this);
        mode_btns_[i] = b;
    }

    /* Key Grid Area: y=34..154 (3 rows of 36px + 2x5px gaps = 118px) */
    grid_wrap_ = lv_obj_create(container_);
    lv_obj_remove_style_all(grid_wrap_);
    lv_obj_set_pos(grid_wrap_, 0, 34);
    lv_obj_set_size(grid_wrap_, kScreenW, 120);
    lv_obj_remove_flag(grid_wrap_, LV_OBJ_FLAG_SCROLLABLE);

    /* Action Bar: y=158..194 (width 218px, x=71..289, r <= 170) */
    action_wrap_ = lv_obj_create(container_);
    lv_obj_remove_style_all(action_wrap_);
    lv_obj_set_pos(action_wrap_, 0, 158);
    lv_obj_set_size(action_wrap_, kScreenW, 36);
    lv_obj_remove_flag(action_wrap_, LV_OBJ_FLAG_SCROLLABLE);

    /* Floating key-press preview bubble (child of parent_ so it can float cleanly above mode row) */
    preview_pill_ = lv_obj_create(parent_);
    lv_obj_remove_style_all(preview_pill_);
    lv_obj_set_size(preview_pill_, 44, 44);
    lv_obj_set_style_radius(preview_pill_, 14, 0);
    lv_obj_set_style_bg_color(preview_pill_, lv_col(t.accent), 0);
    lv_obj_set_style_bg_opa(preview_pill_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(preview_pill_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(preview_pill_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(preview_pill_, LV_OBJ_FLAG_HIDDEN);

    preview_lbl_ = lv_label_create(preview_pill_);
    lv_obj_set_style_text_font(preview_lbl_, &font_ui_28, 0);
    lv_obj_set_style_text_color(preview_lbl_, lv_col(t.accent_fg), 0);
    lv_label_set_text(preview_lbl_, "");
    lv_obj_center(preview_lbl_);

    update_mode_pills();
    rebuild_keys();
}

void RoundKeyboard::destroy()
{
    if (preview_pill_) {
        lv_obj_delete(preview_pill_);
        preview_pill_ = nullptr;
        preview_lbl_ = nullptr;
    }
    if (container_) {
        lv_obj_delete(container_);
        container_ = nullptr;
    }
    grid_wrap_ = action_wrap_ = confirm_btn_ = confirm_lbl_ = nullptr;
    for (int i = 0; i < 4; ++i) {
        mode_btns_[i] = mode_lbls_[i] = nullptr;
    }
    parent_ = nullptr;
}

void RoundKeyboard::set_mode(Mode mode, bool reset_page)
{
    const bool changed = (mode_ != mode);
    mode_ = mode;
    if (reset_page) page_ = 0;
    hide_preview();
    update_mode_pills();
    rebuild_keys();
    if (changed && cbs_.on_mode_changed) {
        cbs_.on_mode_changed(mode_);
    }
}

void RoundKeyboard::set_confirm_text(const char *text)
{
    confirm_text_ = (text && text[0]) ? text : "确认";
    if (confirm_lbl_) {
        lv_label_set_text(confirm_lbl_, confirm_text_.c_str());
    }
}

void RoundKeyboard::set_visible(bool visible)
{
    if (!container_) return;
    hide_preview();
    if (visible) lv_obj_remove_flag(container_, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(container_, LV_OBJ_FLAG_HIDDEN);
}

void RoundKeyboard::restyle()
{
    if (!container_) return;
    const auto &t = theme();
    if (preview_pill_) lv_obj_set_style_bg_color(preview_pill_, lv_col(t.accent), 0);
    if (preview_lbl_) lv_obj_set_style_text_color(preview_lbl_, lv_col(t.accent_fg), 0);
    update_mode_pills();
    rebuild_keys();
}

void RoundKeyboard::update_mode_pills()
{
    const auto &t = theme();
    for (int i = 0; i < 4; ++i) {
        const bool active = (static_cast<uint8_t>(mode_) == static_cast<uint8_t>(i));
        if (mode_btns_[i]) {
            lv_obj_set_style_bg_color(mode_btns_[i], lv_col(active ? t.accent : t.surface), 0);
        }
        if (mode_lbls_[i]) {
            lv_obj_set_style_text_color(mode_lbls_[i], lv_col(active ? t.accent_fg : t.text_sub), 0);
        }
    }
}

void RoundKeyboard::show_preview(lv_obj_t *btn, const char *text)
{
    if (!preview_pill_ || !preview_lbl_ || !btn || !text || !text[0]) return;
    lv_area_t area{};
    lv_obj_get_coords(btn, &area);
    int px = (area.x1 + area.x2) / 2 - 22;
    int py = area.y1 - 48;
    if (px < 40) px = 40;
    if (px > kScreenW - 84) px = kScreenW - 84;
    if (py < 24) py = 24;
    lv_label_set_text(preview_lbl_, text);
    lv_obj_set_pos(preview_pill_, px, py);
    lv_obj_remove_flag(preview_pill_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(preview_pill_);
}

void RoundKeyboard::hide_preview()
{
    if (preview_pill_) {
        lv_obj_add_flag(preview_pill_, LV_OBJ_FLAG_HIDDEN);
    }
}

void RoundKeyboard::rebuild_keys()
{
    if (!grid_wrap_ || !action_wrap_) return;
    lv_obj_clean(grid_wrap_);
    lv_obj_clean(action_wrap_);
    confirm_btn_ = confirm_lbl_ = nullptr;

    const auto &t = theme();
    const bool digits = (mode_ == Mode::Digits);
    const char *const *rows = digits ? kDigitRows
                            : (mode_ == Mode::Lower ? kLowerPages[page_ & 1]
                            : (mode_ == Mode::Upper ? kUpperPages[page_ & 1]
                                                    : kSymPages[page_ & 1]));

    const int key_h = 36;
    const int row_gap = 5;

    for (int r = 0; r < 3; ++r) {
        const char *row = rows[r];
        const int len = static_cast<int>(std::strlen(row));
        if (len <= 0) continue;
        /* Size keys generously for the row count while staying inside W_safe <= 284 px. */
        const int key_gap = digits ? 8 : 5;
        const int key_w = digits ? 74 : (len <= 4 ? 58 : (len == 5 ? 52 : 43));
        const int row_w = len * key_w + (len - 1) * key_gap;
        const int x0 = (kScreenW - row_w) / 2;
        const int y = r * (key_h + row_gap);

        for (int i = 0; i < len; ++i) {
            char ch_txt[2] = {row[i], '\0'};
            lv_obj_t *btn = make_key_btn(grid_wrap_, x0 + i * (key_w + key_gap), y, key_w, key_h, 10,
                                         t.track, t.accent, t.text, ch_txt,
                                         digits ? &font_ui_28 : &font_ui_20);
            lv_obj_set_user_data(btn, reinterpret_cast<void *>(static_cast<uintptr_t>(static_cast<unsigned char>(row[i]))));
            lv_obj_add_event_cb(btn, [](lv_event_t *e) {
                const auto code = lv_event_get_code(e);
                auto *self = static_cast<RoundKeyboard *>(lv_event_get_user_data(e));
                auto *b = lv_event_get_current_target_obj(e);
                if (!self || !b) return;
                const char c = static_cast<char>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(b)));
                if (code == LV_EVENT_PRESSED) {
                    char buf[2] = {c, '\0'};
                    self->show_preview(b, buf);
                } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
                    self->hide_preview();
                } else if (code == LV_EVENT_CLICKED) {
                    self->hide_preview();
                    if (Display::get_instance().is_click_allowed() && c && self->cbs_.on_char) {
                        self->cbs_.on_char(c);
                    }
                }
            }, LV_EVENT_ALL, this);
        }
    }

    /* Bottom Action Row (total 218px, x=71..289, strictly inside r <= 170):
       Digits mode:  [ 0 (52) ] [ 空格 (46) ] [ ⌫ (50) ] [ 确认 (55) ]
       Other modes:  [ 1/2 (46) ] [ 空格 (52) ] [ ⌫ (50) ] [ 确认 (55) ] */
    int x = 71;
    const int act_h = 34;
    if (digits) {
        lv_obj_t *zero = make_key_btn(action_wrap_, x, 0, 52, act_h, 12,
                                      t.track, t.accent, t.text, "0", &font_ui_20);
        lv_obj_add_event_cb(zero, [](lv_event_t *e) {
            const auto code = lv_event_get_code(e);
            auto *self = static_cast<RoundKeyboard *>(lv_event_get_user_data(e));
            auto *b = lv_event_get_current_target_obj(e);
            if (!self) return;
            if (code == LV_EVENT_PRESSED) self->show_preview(b, "0");
            else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) self->hide_preview();
            else if (code == LV_EVENT_CLICKED && Display::get_instance().is_click_allowed() && self->cbs_.on_char) {
                self->cbs_.on_char('0');
            }
        }, LV_EVENT_ALL, this);
        x += 52 + 5;
    } else {
        const char *pg_txt = (page_ & 1) ? "2/2" : "1/2";
        lv_obj_t *pg = make_key_btn(action_wrap_, x, 0, 46, act_h, 12,
                                    t.surface_hi, t.accent, t.text, pg_txt, &font_ui_14);
        lv_obj_add_event_cb(pg, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            if (auto *self = static_cast<RoundKeyboard *>(lv_event_get_user_data(e))) {
                self->page_ ^= 1;
                self->rebuild_keys();
            }
        }, LV_EVENT_CLICKED, this);
        x += 46 + 5;
    }

    const int sp_w = digits ? 46 : 52;
    lv_obj_t *space = make_key_btn(action_wrap_, x, 0, sp_w, act_h, 12,
                                   t.surface, t.surface_press, t.text_sub, "空格", &font_ui_14);
    lv_obj_add_event_cb(space, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<RoundKeyboard *>(lv_event_get_user_data(e)); self && self->cbs_.on_char) {
            self->cbs_.on_char(' ');
        }
    }, LV_EVENT_CLICKED, this);
    x += sp_w + 5;

    lv_obj_t *bs = make_key_btn(action_wrap_, x, 0, 50, act_h, 12,
                                t.surface, t.surface_press, t.text, WI_BACKSP, &font_icons);
    lv_obj_add_event_cb(bs, [](lv_event_t *e) {
        const auto code = lv_event_get_code(e);
        if (code != LV_EVENT_SHORT_CLICKED && code != LV_EVENT_LONG_PRESSED_REPEAT) return;
        auto *self = static_cast<RoundKeyboard *>(lv_event_get_user_data(e));
        if (self && self->cbs_.on_backspace) self->cbs_.on_backspace();
    }, LV_EVENT_ALL, this);
    x += 50 + 5;

    confirm_btn_ = make_key_btn(action_wrap_, x, 0, 55, act_h, 12,
                                t.accent, t.surface_press, t.accent_fg,
                                confirm_text_.c_str(), &font_ui_14, &confirm_lbl_);
    lv_obj_add_event_cb(confirm_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<RoundKeyboard *>(lv_event_get_user_data(e)); self && self->cbs_.on_confirm) {
            self->cbs_.on_confirm();
        }
    }, LV_EVENT_CLICKED, this);
}

} // namespace watch_ui
