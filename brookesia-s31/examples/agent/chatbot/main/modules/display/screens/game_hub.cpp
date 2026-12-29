/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "modules/display/screens/apps_extra.hpp"
#include "modules/display/screens/common.hpp"
#include "modules/display/screens/game_assets.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/game/game_stats.hpp"
#include "private/utils.hpp"
#include "src/misc/cache/instance/lv_image_cache.h"

LV_FONT_DECLARE(font_ui_14);
LV_FONT_DECLARE(font_ui_20);
LV_FONT_DECLARE(font_icons);

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kTwoPi = 6.28318530f;

// The opaque canvas stays below the visible header buttons, which end at y=74.
constexpr int kStageTop = 78;
constexpr int kPinSize = 212;
constexpr int kPinHeight = 256;
constexpr int kPinCY = 182 - kStageTop;
constexpr int kLaunchY = kPinHeight - 32;
constexpr int kPinStepUs = 30000;
constexpr int kPinFlightUs = 2 * kPinStepUs;
constexpr int kSnakeCell = 16;
constexpr int kSnakeSize = 14 * kSnakeCell; /* 224x224 */
using game_assets::kWheelSize;
using game_assets::kHubIconSize;
using game_assets::rgb565;
using game_assets::blend565;
using game_assets::coverage;
using game_assets::buf_rect;
using game_assets::buf_ellipse;
using game_assets::buf_circle;
using game_assets::buf_line;
using game_assets::buf_ring;

constexpr uint32_t kGameAccents[6] = {
    0x38BDF8, /* 2048: Sky Cyan */
    0xFB7185, /* Pin: Rose Magenta */
    0x4ADE80, /* Snake: Emerald */
    0x22D3EE, /* Reflex: Electric Aqua */
    0xA78BFA, /* Schulte: Soft Violet */
    0xF59E0B, /* Wheel: Minted Gold */
};

constexpr uint32_t kGameDomeTints[6] = {
    0x11253D, /* 2048 */
    0x2E1122, /* Pin */
    0x0E2B1C, /* Snake */
    0x0B2834, /* Reflex */
    0x22163B, /* Schulte */
    0x2E1E0B, /* Wheel */
};

constexpr const char *kGameNames[6] = {
    "2048", "见缝插针", "贪吃蛇", "极速反应", "舒尔特", "幸运转盘",
};

/* Curated arcade jewel-toned wheel palette (harmonious luminance in RGB565) */
constexpr uint32_t kWheelPalette[8] = {
    0xA1284C, 0x224F94, 0x125F51, 0x793E99,
    0x9A491A, 0x13667A, 0x4C3998, 0x71425E,
};

inline lv_color_t col(uint32_t hex) { return watch_ui::lv_col(hex); }

// The subview keeps its background until the next navigation. A theme change
// mid-game must not leave rectangles of the new color in a partially erased canvas.
uint16_t canvas_background(lv_obj_t *view)
{
    return lv_color_to_u16(lv_obj_get_style_bg_color(view, LV_PART_MAIN));
}

void invalidate_game_rect(lv_obj_t *image, int x, int y, int width, int height)
{
    lv_area_t area;
    lv_obj_get_coords(image, &area);
    area.x1 += x; area.y1 += y;
    area.x2 = area.x1 + width - 1;
    area.y2 = area.y1 + height - 1;
    lv_obj_invalidate_area(image, &area);
}

/* Crisp radiating golden/mint celebration sparkles */
void draw_sparkles(uint16_t *buf, int w, int h, int cx, int cy, int base_r, int frame_rem, int total_f, uint16_t c1, uint16_t c2)
{
    if (frame_rem <= 0) return;
    const float p = 1.0f - static_cast<float>(frame_rem) / static_cast<float>(std::max(1, total_f));
    const float rad = base_r + p * 28.0f;
    const uint8_t alpha = static_cast<uint8_t>(std::clamp<int>(static_cast<int>((1.0f - p) * 245.0f), 0, 245));
    for (int i = 0; i < 8; ++i) {
        const float ang = i * (kTwoPi / 8.0f) + p * 0.45f;
        const int sx = cx + static_cast<int>(std::cos(ang) * rad);
        const int sy = cy + static_cast<int>(std::sin(ang) * rad);
        const int sr = (i & 1) ? 2 : 3;
        buf_circle(buf, w, h, sx, sy, sr, (i & 1) ? c2 : c1, alpha);
    }
}

/* Circular-safe top HUD round icon button (matches Album bezel-safe coords: (68,39) & (256,39)) */
lv_obj_t *make_hud_icon_btn(lv_obj_t *parent, int x, int y, const char *icon_glyph, uint32_t tint,
                            lv_event_cb_t cb, void *ud)
{
    const auto &t = watch_ui::theme();
    lv_obj_t *btn = lv_obj_create(parent);
    watch_ui::style_card(btn, t.surface_hi, LV_RADIUS_CIRCLE, 0);
    watch_ui::apply_theme_press(btn);
    lv_obj_set_size(btn, 36, 36);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_ext_click_area(btn, 6);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(btn, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_SHORT_CLICKED, ud);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, &font_icons, 0);
    lv_obj_set_style_text_color(lbl, col(tint), 0);
    lv_label_set_text(lbl, icon_glyph);
    lv_obj_center(lbl);
    return btn;
}

/* Top-center compact status pill neatly fitted between (68,39) and (256,39) */
lv_obj_t *make_top_pill(lv_obj_t *parent, const char *text, uint32_t bg, uint32_t fg,
                        lv_obj_t **out_lbl, lv_event_cb_t cb = nullptr, void *ud = nullptr, int w = 136)
{
    lv_obj_t *p = lv_obj_create(parent);
    watch_ui::style_card(p, bg, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(p, w, 32);
    lv_obj_align(p, LV_ALIGN_TOP_MID, 0, 41);
    if (cb) lv_obj_set_ext_click_area(p, 8);
    lv_obj_remove_flag(p, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    if (cb) {
        watch_ui::apply_theme_press(p);
        lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(p, cb, LV_EVENT_SHORT_CLICKED, ud);
    }
    lv_obj_t *l = lv_label_create(p);
    lv_obj_set_style_text_font(l, &font_ui_14, 0);
    lv_obj_set_style_text_color(l, col(fg), 0);
    lv_obj_set_width(l, w - 14);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    if (out_lbl) *out_lbl = l;
    return p;
}

lv_obj_t *make_btn_pill(lv_obj_t *parent, int x, int y, int w, int h, const char *txt,
                        uint32_t bg, uint32_t fg, lv_event_cb_t cb, void *ud, lv_obj_t **out_lbl = nullptr)
{
    lv_obj_t *b = lv_obj_create(parent);
    watch_ui::style_card(b, bg, LV_RADIUS_CIRCLE, 0);
    watch_ui::apply_theme_press(b);
    lv_obj_set_size(b, w, h);
    if (h < 48) lv_obj_set_ext_click_area(b, (48-h+1)/2);
    lv_obj_set_pos(b, x, y);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(b, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &font_ui_14, 0);
    lv_obj_set_style_text_color(l, col(fg), 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (out_lbl) *out_lbl = l;
    return b;
}

lv_obj_t *make_dot(lv_obj_t *parent, int x, int y, int w, int h, int rad, uint32_t hex)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, col(hex), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, rad, 0);
    lv_obj_remove_flag(o, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return o;
}

uint32_t tile_bg_2048(int v)
{
    switch (v) {
    case 0:    return 0x141B29;
    case 2:    return 0x1E2D45;
    case 4:    return 0x1B406A;
    case 8:    return 0x0E7490;
    case 16:   return 0x0369A1;
    case 32:   return 0x4F46E5;
    case 64:   return 0x7C3AED;
    case 128:  return 0xC026D3;
    case 256:  return 0xE11D48;
    case 512:  return 0xC2410C;
    case 1024: return 0xA45408;
    default:   return 0xF59E0B;
    }
}

uint32_t tile_fg_2048(int v)
{
    return (v >= 2048) ? 0x180D02 : 0xF8FAFC;
}

std::vector<std::string> split_pipe(const std::string &s)
{
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t pos = s.find('|', start);
        const std::string item = (pos == std::string::npos) ? s.substr(start) : s.substr(start, pos - start);
        if (!item.empty()) out.push_back(item);
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    return out;
}

std::string utf8_short(const std::string &s, size_t max_chars)
{
    std::string out;
    size_t count = 0;
    for (size_t i = 0; i < s.size() && count < max_chars;) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > s.size()) break;
        out.append(s, i, len);
        i += len;
        ++count;
    }
    return out;
}

float wrap_angle(float a)
{
    while (a < 0.0f) a += kTwoPi;
    while (a >= kTwoPi) a -= kTwoPi;
    return a;
}

float angle_diff(float a, float b)
{
    float d = std::fabs(wrap_angle(a) - wrap_angle(b));
    return d > kPi ? (kTwoPi - d) : d;
}

/* Curved watch-dial horizontal glide + arc lift + opacity fade */
void animate_dial_glide(lv_obj_t *obj, int target_x, int target_y, int offset_x, uint32_t dur_ms = 205)
{
    if (!obj || offset_x == 0) return;
    lv_anim_delete(obj, nullptr);
    lv_obj_set_pos(obj, target_x + offset_x, target_y + 8);
    lv_obj_set_style_opa(obj, 85, 0);

    lv_anim_t ax;
    lv_anim_init(&ax);
    lv_anim_set_var(&ax, obj);
    lv_anim_set_values(&ax, target_x + offset_x, target_x);
    lv_anim_set_duration(&ax, dur_ms);
    lv_anim_set_path_cb(&ax, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&ax, [](void *v, int32_t val) { lv_obj_set_x(static_cast<lv_obj_t *>(v), val); });
    lv_anim_start(&ax);

    lv_anim_t ay;
    lv_anim_init(&ay);
    lv_anim_set_var(&ay, obj);
    lv_anim_set_values(&ay, target_y + 8, target_y);
    lv_anim_set_duration(&ay, dur_ms);
    lv_anim_set_path_cb(&ay, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&ay, [](void *v, int32_t val) { lv_obj_set_y(static_cast<lv_obj_t *>(v), val); });
    lv_anim_start(&ay);

    lv_anim_t ao;
    lv_anim_init(&ao);
    lv_anim_set_var(&ao, obj);
    lv_anim_set_values(&ao, 85, LV_OPA_COVER);
    lv_anim_set_duration(&ao, dur_ms - 35);
    lv_anim_set_path_cb(&ao, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&ao, [](void *v, int32_t val) { lv_obj_set_style_opa(static_cast<lv_obj_t *>(v), val, 0); });
    lv_anim_start(&ao);
}

std::string format_game_best_line(int idx, const watch_game::AllStats &st)
{
    char buf[48];
    if (idx == 0) {
        const auto &g = st.games[0];
        if (g.plays == 0) return "滑动合成相同数字";
        std::snprintf(buf, sizeof(buf), "最高 %lu 分", static_cast<unsigned long>(g.best));
        return buf;
    }
    if (idx == 1) {
        const auto &g = st.games[1];
        if (g.best == 0) {
            std::snprintf(buf, sizeof(buf), "点击发射 · 第 %u 关", static_cast<unsigned>(watch_game::pin_last_level()));
            return buf;
        }
        std::snprintf(buf, sizeof(buf), "已通第 %lu 关", static_cast<unsigned long>(g.best));
        return buf;
    }
    if (idx == 2) {
        const auto &g = st.games[2];
        if (g.plays == 0) return "滑动转向 · 吃果实";
        std::snprintf(buf, sizeof(buf), "最高 %lu 分", static_cast<unsigned long>(g.best));
        return buf;
    }
    if (idx == 3) {
        const auto &g = st.games[3];
        if (g.best == 0) return "点击亮起的圆";
        std::snprintf(buf, sizeof(buf), "最快 %lu ms", static_cast<unsigned long>(g.best));
        return buf;
    }
    if (idx == 4) {
        const auto &g = st.games[4];
        if (g.best == 0 && g.aux == 0) return "从小到大点击";
        const uint32_t cs = g.best > 0 ? g.best : g.aux;
        std::snprintf(buf, sizeof(buf), "%s %lu.%02lus", g.best > 0 ? "3x3" : "4x4",
                      static_cast<unsigned long>(cs / 100), static_cast<unsigned long>(cs % 100));
        return buf;
    }
    if (st.wheel_plays == 0) return "转盘 · 骰子 · 硬币";
    std::snprintf(buf, sizeof(buf), "已抽签 %lu 次", static_cast<unsigned long>(st.wheel_plays));
    return buf;
}

} // namespace

/* ============================================================================
 * ScreenGame Lifecycle & Navigation
 * ========================================================================== */

ScreenGame::ScreenGame()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Game))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        if (root_) watch_ui::apply_screen_bg(root_);
        if (panel_) watch_ui::apply_screen_bg(panel_);
        if (active_view_ == View::Hub) {
            build_hub_view();
        }
    });
}

ScreenGame::~ScreenGame()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    stop_active_timers();
    free_game_canvases();
    free_hub_icon();
    destroy_ui();
}

void ScreenGame::stop_active_timers()
{
    if (game_timer_) {
        lv_timer_delete(game_timer_);
        game_timer_ = nullptr;
    }
    for (auto &labels : record_labels_) labels = {};
}

bool ScreenGame::make_canvas(lv_obj_t *parent, int size, int y, lv_obj_t *&image, uint16_t *&pixels, int height)
{
    if (!height) height = size;
    const size_t bytes = size * height * sizeof(uint16_t);
    pixels = static_cast<uint16_t *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels) {
        lv_obj_center(watch_ui::create_solid_pill(sub_view_, "内存不足", 0x351420, watch_ui::C_CORAL, 140, 40));
        return false;
    }
    std::fill_n(pixels, size * height, canvas_background(sub_view_));
    canvas_dsc_ = {};
    canvas_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    canvas_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    canvas_dsc_.header.w = size;
    canvas_dsc_.header.h = height;
    canvas_dsc_.header.stride = size * 2;
    canvas_dsc_.data_size = bytes;
    canvas_dsc_.data = reinterpret_cast<const uint8_t *>(pixels);
    image = lv_image_create(parent);
    if (!image) {
        canvas_dsc_ = {};
        heap_caps_free(pixels);
        pixels = nullptr;
        return false;
    }
    lv_image_set_src(image, &canvas_dsc_);
    lv_obj_align(image, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
    return true;
}

void ScreenGame::free_game_canvases()
{
    if (pin_canvas_) lv_image_set_src(pin_canvas_, nullptr);
    if (snake_canvas_) lv_image_set_src(snake_canvas_, nullptr);
    if (whl_canvas_) lv_image_set_src(whl_canvas_, nullptr);
    if (canvas_dsc_.data != nullptr) {
        lv_image_cache_drop(&canvas_dsc_);
        canvas_dsc_ = {};
    }
    if (pin_buf_) { heap_caps_free(pin_buf_); pin_buf_ = nullptr; }
    if (snake_buf_) { heap_caps_free(snake_buf_); snake_buf_ = nullptr; }
    if (whl_buf_) { heap_caps_free(whl_buf_); whl_buf_ = nullptr; }
}

void ScreenGame::free_hub_icon()
{
    if (hub_icon_img_) lv_image_set_src(hub_icon_img_, nullptr);
    hub_icon_img_ = nullptr;
    if (hub_icon_dsc_.data != nullptr) {
        lv_image_cache_drop(&hub_icon_dsc_);
        hub_icon_dsc_ = {};
    }
    if (hub_icon_buf_) {
        heap_caps_free(hub_icon_buf_);
        hub_icon_buf_ = nullptr;
    }
}

void ScreenGame::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    watch_ui::apply_screen_bg(root_);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    watch_ui::apply_screen_bg(panel_);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    hub_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(hub_view_);
    lv_obj_set_size(hub_view_, 360, 360);
    lv_obj_remove_flag(hub_view_, LV_OBJ_FLAG_SCROLLABLE);

    sub_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(sub_view_);
    lv_obj_set_size(sub_view_, 360, 360);
    lv_obj_remove_flag(sub_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(sub_view_, LV_OBJ_FLAG_HIDDEN);

    build_hub_view();
}

void ScreenGame::destroy_ui()
{
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = hub_view_ = hub_arc_ = hub_card_ = hub_stage_top_ = hub_icon_img_ = nullptr;
    hub_name_lbl_ = hub_best_lbl_ = hub_rec_sub_ = hub_peek_l_ = hub_peek_r_ = sub_view_ = nullptr;
    for (int i = 0; i < 6; ++i) hub_dots_[i] = nullptr;
}

/* ============================================================================
 * Game carousel and records shortcut
 * ========================================================================== */

void ScreenGame::build_hub_view()
{
    if (!hub_view_) return;
    free_hub_icon();
    lv_obj_clean(hub_view_);
    const auto &t = watch_ui::theme();

    /* Outer Dial segment indicates the selected game */
    hub_arc_ = lv_arc_create(hub_view_);
    lv_obj_set_size(hub_arc_, 340, 340);
    lv_obj_center(hub_arc_);
    lv_arc_set_bg_angles(hub_arc_, 0, 360);
    lv_arc_set_range(hub_arc_, 0, 100);
    lv_arc_set_value(hub_arc_, 100);
    lv_obj_remove_style(hub_arc_, nullptr, LV_PART_KNOB);
    lv_obj_set_style_arc_width(hub_arc_, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_color(hub_arc_, col(0x182234), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(hub_arc_, 160, LV_PART_MAIN);
    lv_obj_set_style_arc_width(hub_arc_, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(hub_arc_, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(hub_arc_, col(kGameAccents[hub_idx_]), LV_PART_INDICATOR);
    lv_obj_remove_flag(hub_arc_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    /* Top Trophy Records Capsule (centered inside top safe arc y=26..54) */
    lv_obj_t *rec_pill = lv_obj_create(hub_view_);
    watch_ui::style_card(rec_pill, 0x1A1812, LV_RADIUS_CIRCLE, 0);
    watch_ui::apply_theme_press(rec_pill);
    lv_obj_set_size(rec_pill, 148, 32);
    lv_obj_align(rec_pill, LV_ALIGN_TOP_MID, 0, 29);
    lv_obj_set_ext_click_area(rec_pill, 8);
    lv_obj_add_flag(rec_pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(rec_pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(rec_pill, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        if (self) {
            self->direct_entry_ = false;
            self->open_view(View::RecordMenu, btn);
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    for (int i = 0; i < 3; ++i)
        make_dot(rec_pill, 16 + i * 6, 15 - i * 4, 4, 7 + i * 4, 2, 0xFBBF24);
    hub_rec_sub_ = lv_label_create(rec_pill);
    lv_obj_set_style_text_font(hub_rec_sub_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hub_rec_sub_, col(0xFDE68A), 0);
    lv_label_set_text(hub_rec_sub_, "游戏记录");
    lv_obj_align(hub_rec_sub_, LV_ALIGN_CENTER, 10, 0);

    /* Tactile Left / Right Circular Arrow Buttons (exposes every slide without requiring swipe!) */
    hub_peek_l_ = make_hud_icon_btn(hub_view_, 22, 162, WI_BACK, 0x94A3B8, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e))) (void)self->handle_h_swipe(-1);
    }, this);
    lv_obj_set_style_bg_opa(hub_peek_l_, 150, 0);

    hub_peek_r_ = make_hud_icon_btn(hub_view_, 302, 162, WI_CHEV_R, 0x94A3B8, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e))) (void)self->handle_h_swipe(+1);
    }, this);
    lv_obj_set_style_bg_opa(hub_peek_r_, 150, 0);

    // A single touch surface, with the artwork on a round, tinted disc.
    hub_card_ = lv_obj_create(hub_view_);
    watch_ui::style_card(hub_card_, t.bg, LV_RADIUS_CIRCLE, 0);
    watch_ui::apply_theme_press(hub_card_);
    lv_obj_set_size(hub_card_, 212, 208);
    lv_obj_set_pos(hub_card_, 74, 74);
    lv_obj_add_flag(hub_card_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(hub_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(hub_card_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        if (!self || !card) return;
        static constexpr View kViews[6] = {
            View::G2048, View::Pin, View::Snake, View::Reflex, View::Schulte, View::Wheel,
        };
        self->direct_entry_ = false;
        if (self->hub_idx_ == 5) self->whl_mode_ = 0;
        self->open_view(kViews[std::clamp(self->hub_idx_, 0, 5)], card);
    }, LV_EVENT_SHORT_CLICKED, this);

    hub_stage_top_ = make_dot(hub_card_, 48, 4, 116, 116, LV_RADIUS_CIRCLE, kGameDomeTints[hub_idx_]);
    hub_icon_buf_ = static_cast<uint16_t *>(
        heap_caps_malloc(kHubIconSize * kHubIconSize * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (hub_icon_buf_) {
        std::memset(&hub_icon_dsc_, 0, sizeof(hub_icon_dsc_));
        hub_icon_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        hub_icon_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        hub_icon_dsc_.header.w = kHubIconSize;
        hub_icon_dsc_.header.h = kHubIconSize;
        hub_icon_dsc_.header.stride = kHubIconSize * 2;
        hub_icon_dsc_.data_size = kHubIconSize * kHubIconSize * 2;
        hub_icon_dsc_.data = reinterpret_cast<const uint8_t *>(hub_icon_buf_);

        hub_icon_img_ = lv_image_create(hub_stage_top_);
        lv_image_set_src(hub_icon_img_, &hub_icon_dsc_);
        lv_obj_center(hub_icon_img_);
        lv_obj_remove_flag(hub_icon_img_, LV_OBJ_FLAG_CLICKABLE);
    }

    hub_name_lbl_ = lv_label_create(hub_card_);
    lv_obj_set_style_text_font(hub_name_lbl_, &font_ui_20, 0);
    lv_obj_set_style_text_color(hub_name_lbl_, col(0xFFFFFF), 0);
    lv_obj_align(hub_name_lbl_, LV_ALIGN_TOP_MID, 0, 132);

    hub_best_lbl_ = lv_label_create(hub_card_);
    lv_obj_set_style_text_font(hub_best_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hub_best_lbl_, col(kGameAccents[hub_idx_]), 0);
    lv_obj_align(hub_best_lbl_, LV_ALIGN_BOTTOM_MID, 0, -22);

    /* Bottom 6-dot non-clickable page indicator */
    for (int i = 0; i < 6; ++i) {
        hub_dots_[i] = make_dot(hub_view_, 0, 304, 6, 6, LV_RADIUS_CIRCLE, t.surface_hi);
    }

    render_hub_card(0);
    refresh_hub_badges();
}

void ScreenGame::render_hub_card(int anim_dir)
{
    hub_idx_ = std::clamp(hub_idx_, 0, 5);
    const uint32_t accent = kGameAccents[hub_idx_];
    const uint32_t dome = kGameDomeTints[hub_idx_];

    if (hub_arc_) {
        /* 54-degree luminous segment orbiting around top-to-clockwise slot */
        const int start_deg = (243 + hub_idx_ * 60) % 360;
        const int end_deg = (start_deg + 54) % 360;
        lv_arc_set_angles(hub_arc_, start_deg, end_deg);
        lv_obj_set_style_arc_color(hub_arc_, col(accent), LV_PART_INDICATOR);
    }
    if (hub_stage_top_) {
        lv_obj_set_style_bg_color(hub_stage_top_, col(dome), 0);
    }
    if (hub_icon_buf_ && hub_icon_img_) {
        game_assets::draw_badge(hub_icon_buf_, hub_idx_, dome, accent);
        lv_obj_invalidate(hub_icon_img_);
    }

    if (hub_name_lbl_) lv_label_set_text(hub_name_lbl_, kGameNames[hub_idx_]);
    if (hub_best_lbl_) {
        const auto st = watch_game::snapshot();
        lv_label_set_text(hub_best_lbl_, format_game_best_line(hub_idx_, st).c_str());
        lv_obj_set_style_text_color(hub_best_lbl_, col(accent), 0);
    }

    if (hub_peek_l_) {
        if (hub_idx_ > 0) lv_obj_remove_flag(hub_peek_l_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(hub_peek_l_, LV_OBJ_FLAG_HIDDEN);
    }
    if (hub_peek_r_) {
        if (hub_idx_ < 5) lv_obj_remove_flag(hub_peek_r_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(hub_peek_r_, LV_OBJ_FLAG_HIDDEN);
    }

    constexpr int kDotGap = 6;
    constexpr int kActiveW = 20;
    constexpr int kIdleW = 6;
    const int total_w = 5 * kIdleW + kActiveW + 5 * kDotGap;
    int x = (360 - total_w) / 2;
    for (int i = 0; i < 6; ++i) {
        if (!hub_dots_[i]) continue;
        const bool on = (i == hub_idx_);
        const int dw = on ? kActiveW : kIdleW;
        lv_obj_set_size(hub_dots_[i], dw, 6);
        lv_obj_set_pos(hub_dots_[i], x, 304);
        lv_obj_set_style_bg_color(hub_dots_[i], col(on ? accent : 0x334155), 0);
        x += dw + kDotGap;
    }

    if (anim_dir != 0 && hub_card_) {
        animate_dial_glide(hub_card_, 74, 74, anim_dir > 0 ? 54 : -54, 200);
    }
}

void ScreenGame::refresh_hub_badges()
{
    if (hub_rec_sub_) {
        char buf[40];
        std::snprintf(buf, sizeof(buf), "战绩 · %lu 局", static_cast<unsigned long>(watch_game::total_plays()));
        lv_label_set_text(hub_rec_sub_, buf);
    }
    if (hub_best_lbl_) {
        const auto st = watch_game::snapshot();
        lv_label_set_text(hub_best_lbl_, format_game_best_line(hub_idx_, st).c_str());
    }
}

void ScreenGame::open_view(View v, lv_obj_t *reveal_anchor)
{
    auto commit = [this, v]() {
        if (active_view_ == View::G2048) save_2048();
        stop_active_timers();
        free_game_canvases();
        pin_canvas_ = snake_canvas_ = whl_canvas_ = nullptr;
        pin_picker_modal_ = pin_core_lbl_ = rfx_arc_ = nullptr;
        if (v == View::RecordMenu && active_view_ != View::RecordDetail) record_scroll_ = 0;
        active_view_ = v;

        if (v == View::Hub) {
            direct_entry_ = false;
            if (sub_view_) {
                lv_obj_clean(sub_view_);
                lv_obj_add_flag(sub_view_, LV_OBJ_FLAG_HIDDEN);
            }
            if (hub_view_) {
                render_hub_card(0);
                refresh_hub_badges();
                lv_obj_remove_flag(hub_view_, LV_OBJ_FLAG_HIDDEN);
            }
            return;
        }

        if (hub_view_) lv_obj_add_flag(hub_view_, LV_OBJ_FLAG_HIDDEN);
        if (sub_view_) {
            lv_obj_clean(sub_view_);
            watch_ui::apply_screen_bg(sub_view_);
            lv_obj_remove_flag(sub_view_, LV_OBJ_FLAG_HIDDEN);
        }

        switch (v) {
        case View::G2048: build_2048_view(); break;
        case View::Pin: build_pin_view(); break;
        case View::Snake: build_snake_view(); break;
        case View::Reflex: build_reflex_view(); break;
        case View::Schulte: build_schulte_view(); break;
        case View::Wheel: build_wheel_view(); break;
        case View::RecordMenu: build_record_menu_view(); break;
        case View::RecordDetail: build_record_detail_view(record_detail_idx_); break;
        default: break;
        }
        if (v == View::RecordMenu || (v == View::RecordDetail && record_detail_idx_ < 5)) {
            refresh_record_best(true);
            // Only LVGL touches these labels. The cloud worker just publishes a snapshot.
            game_timer_ = lv_timer_create([](lv_timer_t *tm) {
                auto *self = static_cast<ScreenGame *>(lv_timer_get_user_data(tm));
                self->refresh_record_best(false);
            }, 500, this);
        }
    };

    if (reveal_anchor != nullptr && is_active_.load(std::memory_order_acquire)) {
        Display::get_instance().reveal_from(reveal_anchor, commit, 135, Display::RevealTarget::InPlace);
    } else {
        commit();
    }
}

void ScreenGame::add_back_button()
{
    make_hud_icon_btn(sub_view_, 68, 39, WI_BACK, watch_ui::theme().text, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        self->request_exit_to_caller();
    }, this);
}

void ScreenGame::request_exit_to_caller()
{
    if (handle_back()) return;
    Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::EdgeScrollRight));
}

bool ScreenGame::can_handle_h_swipe(int delta) const
{
    if (active_view_ == View::Hub) {
        return (delta > 0) || (hub_idx_ > 0);
    }
    if (active_view_ == View::Wheel) {
        return whl_spinning_ || whl_alt_ticks_ > 0 || (delta > 0) || (whl_mode_ > 0);
    }
    return false;
}

bool ScreenGame::handle_h_swipe(int delta)
{
    if (active_view_ == View::Hub) {
        if (delta > 0) {
            if (hub_idx_ < 5) {
                ++hub_idx_;
                render_hub_card(+1);
            }
            return true;
        }
        if (delta < 0 && hub_idx_ > 0) {
            --hub_idx_;
            render_hub_card(-1);
            return true;
        }
        return false;
    }
    if (active_view_ == View::Wheel) {
        if (!whl_buf_) return false;
        if (whl_spinning_ || whl_alt_ticks_ > 0) return true;
        if (delta > 0) {
            if (whl_mode_ < 3) {
                set_wheel_mode(whl_mode_ + 1, +1);
            }
            return true;
        }
        if (delta < 0 && whl_mode_ > 0) {
            set_wheel_mode(whl_mode_ - 1, -1);
            return true;
        }
        return false;
    }
    return false;
}

bool ScreenGame::can_handle_back_internally() const
{
    if (pin_picker_modal_ != nullptr) return true;
    if (active_view_ == View::RecordDetail) return true;
    if (active_view_ != View::Hub && !direct_entry_) return true;
    return false;
}

bool ScreenGame::handle_back()
{
    if (pin_picker_modal_ != nullptr) {
        close_pin_picker();
        return true;
    }
    if (active_view_ == View::RecordDetail) {
        open_view(View::RecordMenu);
        return true;
    }
    if (active_view_ != View::Hub && !direct_entry_) {
        open_view(View::Hub);
        return true;
    }
    return false;
}

void ScreenGame::move_dir(int dir)
{
    if (!is_active_.load(std::memory_order_acquire) || dir < 0 || dir > 3) return;
    if (active_view_ == View::G2048) {
        if (g2048_over_) return;
        std::memset(g2048_merged_, 0, sizeof(g2048_merged_));
        if (slide_2048(dir)) {
            spawn_2048_tile();
            if (!can_move_2048()) {
                g2048_over_ = true;
                save_2048();
            }
            render_2048();
        }
    } else if (active_view_ == View::Snake) {
        if (!snake_buf_ || snake_over_) return;
        if (!snake_started_) {
            if (dir == 0) return;
            snake_dir_ = static_cast<int8_t>(dir);
            snake_next_dir_ = static_cast<int8_t>(dir);
            snake_started_ = true;
            snake_last_step_us_ = esp_timer_get_time();
            if (snake_hint_lbl_) lv_obj_add_flag(snake_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
            render_snake();
            return;
        }
        // Retain two perpendicular turns between steps. A reversal against
        // either the current or last queued direction is never legal.
        if ((dir / 2) == (snake_next_dir_ / 2)) return;
        if (snake_next_dir_ == snake_dir_) snake_next_dir_ = dir;
        else if (snake_queued_ < 0) snake_queued_ = dir;
    }
}

const char *ScreenGame::entry_name(GameEntry entry)
{
    const unsigned id = static_cast<unsigned>(entry);
    if (id >= 1 && id <= 6) return kGameNames[id - 1];
    if (entry == GameEntry::Dice) return "骰子";
    if (entry == GameEntry::Coin) return "硬币";
    if (entry == GameEntry::Records) return "游戏记录";
    return "游戏盒";
}

void ScreenGame::open_game_direct(GameEntry entry, bool auto_spin)
{
    direct_entry_ = (entry != GameEntry::Hub);

    switch (entry) {
    case GameEntry::G2048: hub_idx_ = 0; open_view(View::G2048); break;
    case GameEntry::Pin: hub_idx_ = 1; open_view(View::Pin); break;
    case GameEntry::Snake: hub_idx_ = 2; open_view(View::Snake); break;
    case GameEntry::Reflex: hub_idx_ = 3; open_view(View::Reflex); break;
    case GameEntry::Schulte: hub_idx_ = 4; open_view(View::Schulte); break;
    case GameEntry::Wheel:
        hub_idx_ = 5;
        whl_mode_ = 0;
        open_view(View::Wheel);
        if (auto_spin) trigger_wheel_spin();
        break;
    case GameEntry::Dice:
        hub_idx_ = 5;
        whl_mode_ = 2;
        open_view(View::Wheel);
        if (auto_spin) trigger_wheel_spin();
        break;
    case GameEntry::Coin:
        hub_idx_ = 5;
        whl_mode_ = 3;
        open_view(View::Wheel);
        if (auto_spin) trigger_wheel_spin();
        break;
    case GameEntry::Records:
        open_view(View::RecordMenu);
        break;
    default:
        direct_entry_ = false;
        open_view(View::Hub);
        break;
    }
}

void ScreenGame::open_wheel_direct(bool auto_spin)
{
    open_game_direct(GameEntry::Wheel, auto_spin);
}

void ScreenGame::reload_wheel_config()
{
    if (active_view_ != View::Wheel || whl_mode_ != 0 || !whl_buf_) return;
    if (whl_spinning_) whl_reload_ = true;
    else set_wheel_mode(0, 0);
}

bool ScreenGame::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (root_) watch_ui::apply_screen_bg(root_);
    if (panel_) watch_ui::apply_screen_bg(panel_);
    // The display group's on_open selects any voice-requested game once,
    // before the first present. The MCP worker never mutates this view.
    direct_entry_ = false;
    open_view(View::Hub);
    lv_screen_load(root_);

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
        }), false, "Failed to activate LVGL display source"
    );
    return true;
}

bool ScreenGame::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    open_view(View::Hub);
    return true;
}

/* ============================================================================
 * Game records, newest first
 * ========================================================================== */

void ScreenGame::refresh_record_best(bool initial)
{
    const auto gb = watch_game::global_best();
    if (!initial && gb.revision == record_revision_) return;
    record_revision_ = gb.revision;
    const watch_game::GlobalEntry *entries[] = {
        &gb.g2048, &gb.pin, &gb.snake, &gb.reflex, &gb.schulte3, &gb.schulte4,
    };

    for (int i = 0; i < 6; ++i) {
        const auto &labels = record_labels_[i];
        if (!labels.score) continue;
        const auto &e = *entries[i];
        const char *grid = i == 4 ? "3x3 " : i == 5 ? "4x4 " : "";
        const char *detail_tag = i == 1 ? "全网最高" : i >= 3 ? "全网最快" : "全网最佳";
        const char *tag = labels.holder ? detail_tag : e.is_self ? "全网第一" : "全网";
        char score[64], holder[80];
        if (!gb.valid || !e.value) {
            std::snprintf(score, sizeof(score), "%s全网最佳 · %s", grid, gb.valid ? "虚位以待" : "暂未同步");
        } else if (i == 0 || i == 2) {
            std::snprintf(score, sizeof(score), "%s %lu 分", tag, static_cast<unsigned long>(e.value));
        } else if (i == 1) {
            std::snprintf(score, sizeof(score), "%s 第 %lu 关", tag, static_cast<unsigned long>(e.value));
        } else if (i == 3) {
            std::snprintf(score, sizeof(score), "%s %lu ms", tag, static_cast<unsigned long>(e.value));
        } else {
            std::snprintf(score, sizeof(score), "%s%s %lu.%02lus", grid, tag,
                          static_cast<unsigned long>(e.value / 100), static_cast<unsigned long>(e.value % 100));
        }
        if (initial || std::strcmp(lv_label_get_text(labels.score), score)) lv_label_set_text(labels.score, score);
        if (!labels.holder) continue;
        const auto players = static_cast<unsigned long>(gb.players);
        if (!gb.valid) std::snprintf(holder, sizeof(holder), "联网绑定云端后自动更新");
        else if (!e.value) std::snprintf(holder, sizeof(holder), "全网 %lu 台喵伴在榜", players);
        else if (e.is_self) std::snprintf(holder, sizeof(holder), "本机全网第一 · 共 %lu 台", players);
        else std::snprintf(holder, sizeof(holder), "保持者 %s · 共 %lu 台", e.holder[0] ? e.holder : "喵友", players);
        if (initial || std::strcmp(lv_label_get_text(labels.holder), holder)) lv_label_set_text(labels.holder, holder);
    }
}

void ScreenGame::build_record_menu_view()
{
    const auto &t = watch_ui::theme();
    const auto st = watch_game::snapshot();

    add_back_button();
    make_top_pill(sub_view_, "游戏记录", 0x1A1812, 0xF59E0B, nullptr);

    lv_obj_t *list = lv_obj_create(sub_view_);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 250, 246);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 82);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_style_pad_bottom(list, 60, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    for (int i = 0; i < 6; ++i) {
        // Reserve both Schulte rows before the first cloud response so no scroll position shifts.
        const int rows = i == 5 ? 0 : i == 4 ? 2 : 1;
        const int row_h = rows == 0 ? 62 : 56 + rows * 20;
        lv_obj_t *row = lv_obj_create(list);
        watch_ui::style_card(row, t.surface, 18, 0);
        watch_ui::apply_theme_press(row);
        lv_obj_set_size(row, 232, row_h);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, col(kGameAccents[i]), 0);
        lv_obj_set_style_border_opa(row, 75, 0);
        lv_obj_add_flag(row, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(row, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(row, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            self->record_scroll_ = lv_obj_get_scroll_y(lv_obj_get_parent(btn));
            self->record_detail_idx_ = static_cast<uint8_t>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
            self->open_view(View::RecordDetail, btn);
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *badge = make_dot(row, 12, (row_h - 24) / 2, 24, 24, 8, kGameDomeTints[i]);
        lv_obj_set_style_border_width(badge, 1, 0);
        lv_obj_set_style_border_color(badge, col(kGameAccents[i]), 0);
        make_dot(badge, 7, 7, 10, 10, LV_RADIUS_CIRCLE, kGameAccents[i]);

        lv_obj_t *nl = lv_label_create(row);
        lv_obj_set_style_text_font(nl, &font_ui_20, 0);
        lv_obj_set_style_text_color(nl, col(t.text), 0);
        lv_label_set_text(nl, kGameNames[i]);
        lv_obj_set_pos(nl, 44, 6);

        lv_obj_t *sl = lv_label_create(row);
        lv_obj_set_style_text_font(sl, &font_ui_14, 0);
        lv_obj_set_style_text_color(sl, col(kGameAccents[i]), 0);
        lv_label_set_text(sl, format_game_best_line(i, st).c_str());
        lv_obj_set_pos(sl, 44, 32);

        for (int j = 0; j < rows; ++j) {
            lv_obj_t *gl = lv_label_create(row);
            record_labels_[i + j].score = gl;
            lv_obj_set_style_text_font(gl, &font_ui_14, 0);
            lv_obj_set_style_text_color(gl, col(0xF5A814), 0);
            lv_obj_set_size(gl, 182, lv_font_get_line_height(&font_ui_14));
            lv_label_set_long_mode(gl, LV_LABEL_LONG_DOT);
            lv_obj_set_pos(gl, 44, 52 + j * 20);
        }

        const uint32_t plays = (i == 5) ? st.wheel_plays : st.games[i].plays;
        char pb[28];
        std::snprintf(pb, sizeof(pb), "%lu局 >", static_cast<unsigned long>(plays));
        lv_obj_t *pl = lv_label_create(row);
        lv_obj_set_style_text_font(pl, &font_ui_14, 0);
        lv_obj_set_style_text_color(pl, col(t.text_sub), 0);
        lv_label_set_text(pl, pb);
        lv_obj_align(pl, LV_ALIGN_TOP_RIGHT, -12, 10);
    }
    if (record_scroll_ > 0) {
        lv_obj_update_layout(list);
        lv_obj_scroll_to_y(list, record_scroll_, LV_ANIM_OFF);
    }
}

void ScreenGame::build_record_detail_view(uint8_t game_idx)
{
    const uint8_t idx = static_cast<uint8_t>(std::min<int>(game_idx, 5));
    const auto &t = watch_ui::theme();
    const auto st = watch_game::snapshot();
    const uint32_t acc = kGameAccents[idx];

    add_back_button();
    make_top_pill(sub_view_, kGameNames[idx], kGameDomeTints[idx], acc, nullptr);

    lv_obj_t *list = lv_obj_create(sub_view_);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 250, 246);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 82);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_style_pad_bottom(list, 60, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    lv_obj_t *kpi = lv_obj_create(list);
    watch_ui::style_card(kpi, kGameDomeTints[idx], 18, 0);
    lv_obj_set_size(kpi, 232, 68);
    lv_obj_set_style_border_width(kpi, 1, 0);
    lv_obj_set_style_border_color(kpi, col(acc), 0);
    lv_obj_set_style_border_opa(kpi, 120, 0);
    lv_obj_remove_flag(kpi, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(kpi, LV_OBJ_FLAG_SCROLL_CHAIN);

    char k1[48], k2[56];
    if (idx == 0) {
        const auto &g = st.games[0];
        std::snprintf(k1, sizeof(k1), "最高 %lu 分", static_cast<unsigned long>(g.best));
        std::snprintf(k2, sizeof(k2), "最大块 %lu · 共 %lu 局", static_cast<unsigned long>(g.aux), static_cast<unsigned long>(g.plays));
    } else if (idx == 1) {
        const auto &g = st.games[1];
        std::snprintf(k1, sizeof(k1), "最高第 %lu 关", static_cast<unsigned long>(g.best));
        std::snprintf(k2, sizeof(k2), "通关 %lu 次 · 共 %lu 局", static_cast<unsigned long>(g.aux), static_cast<unsigned long>(g.plays));
    } else if (idx == 2) {
        const auto &g = st.games[2];
        std::snprintf(k1, sizeof(k1), "最高 %lu 分", static_cast<unsigned long>(g.best));
        std::snprintf(k2, sizeof(k2), "最长 %lu 节 · 共 %lu 局", static_cast<unsigned long>(g.aux), static_cast<unsigned long>(g.plays));
    } else if (idx == 3) {
        const auto &g = st.games[3];
        if (g.best > 0) std::snprintf(k1, sizeof(k1), "最快 %lu ms", static_cast<unsigned long>(g.best));
        else std::snprintf(k1, sizeof(k1), "最快 --");
        std::snprintf(k2, sizeof(k2), "共测 %lu 局", static_cast<unsigned long>(g.plays));
    } else if (idx == 4) {
        const auto &g = st.games[4];
        if (g.best > 0) std::snprintf(k1, sizeof(k1), "3x3 %lu.%02lus", static_cast<unsigned long>(g.best / 100), static_cast<unsigned long>(g.best % 100));
        else std::snprintf(k1, sizeof(k1), "3x3 --");
        if (g.aux > 0) std::snprintf(k2, sizeof(k2), "4x4 %lu.%02lus · %lu 局", static_cast<unsigned long>(g.aux / 100), static_cast<unsigned long>(g.aux % 100), static_cast<unsigned long>(g.plays));
        else std::snprintf(k2, sizeof(k2), "4x4 -- · 共 %lu 局", static_cast<unsigned long>(g.plays));
    } else {
        std::snprintf(k1, sizeof(k1), "共转 %lu 次", static_cast<unsigned long>(st.wheel_plays));
        std::snprintf(k2, sizeof(k2), "最近 %u 条结果", static_cast<unsigned>(st.wheel_count));
    }

    lv_obj_t *kl1 = lv_label_create(kpi);
    lv_obj_set_style_text_font(kl1, &font_ui_20, 0);
    lv_obj_set_style_text_color(kl1, col(acc), 0);
    lv_label_set_text(kl1, k1);
    lv_obj_align(kl1, LV_ALIGN_TOP_MID, 0, 10);

    lv_obj_t *kl2 = lv_label_create(kpi);
    lv_obj_set_style_text_font(kl2, &font_ui_14, 0);
    lv_obj_set_style_text_color(kl2, col(0xCBD5E1), 0);
    lv_label_set_text(kl2, k2);
    lv_obj_align(kl2, LV_ALIGN_BOTTOM_MID, 0, -10);

    const int rows = idx == 5 ? 0 : idx == 4 ? 2 : 1;
    for (int j = 0; j < rows; ++j) {
        auto &labels = record_labels_[idx + j];
        lv_obj_t *gkpi = lv_obj_create(list);
        watch_ui::style_card(gkpi, 0x241B0B, 16, 0);
        lv_obj_set_size(gkpi, 232, 54);
        lv_obj_set_style_border_width(gkpi, 1, 0);
        lv_obj_set_style_border_color(gkpi, col(0xF5A814), 0);
        lv_obj_set_style_border_opa(gkpi, 130, 0);
        lv_obj_remove_flag(gkpi, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(gkpi, LV_OBJ_FLAG_SCROLL_CHAIN);

        lv_obj_t *gl1 = lv_label_create(gkpi);
        lv_obj_set_style_text_font(gl1, &font_ui_14, 0);
        lv_obj_set_style_text_color(gl1, col(0xF5A814), 0);
        labels.score = gl1;
        lv_obj_align(gl1, LV_ALIGN_TOP_MID, 0, 8);

        lv_obj_t *gl2 = lv_label_create(gkpi);
        lv_obj_set_style_text_font(gl2, &font_ui_14, 0);
        lv_obj_set_style_text_color(gl2, col(0xCBD5E1), 0);
        labels.holder = gl2;
        lv_obj_set_size(gl2, 212, lv_font_get_line_height(&font_ui_14));
        lv_obj_set_style_text_align(gl2, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(gl2, LV_LABEL_LONG_DOT);
        lv_obj_align(gl2, LV_ALIGN_BOTTOM_MID, 0, -8);
    }

    auto fmt_time = [](uint32_t ts, char *out, size_t cap) {
        if (ts < 1700000000u) { std::snprintf(out, cap, "--:--"); return; }
        const time_t tt = static_cast<time_t>(ts);
        struct tm tmv{};
        localtime_r(&tt, &tmv);
        std::snprintf(out, cap, "%02d/%02d %02d:%02d", tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
    };

    const int count = (idx == 5) ? st.wheel_count : st.games[idx].recent_count;
    if (count == 0) {
        lv_obj_t *em = lv_label_create(list);
        lv_obj_set_style_text_font(em, &font_ui_14, 0);
        lv_obj_set_style_text_color(em, col(t.text_sub), 0);
        lv_label_set_text(em, "暂无游玩记录");
    } else {
        for (int i = 0; i < count; ++i) {
            lv_obj_t *row = lv_obj_create(list);
            watch_ui::style_card(row, t.surface, 14, 0);
            lv_obj_set_size(row, 232, 40);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);

            const uint32_t dot_c = i == 0 ? acc : 0x475569;
            make_dot(row, 10, 16, 8, 8, LV_RADIUS_CIRCLE, dot_c);

            char left[64], right[56];
            if (idx == 5) {
                std::snprintf(left, sizeof(left), "%s", st.wheel_recent[i].result);
                fmt_time(st.wheel_recent[i].ts, right, sizeof(right));
            } else {
                const auto &r = st.games[idx].recent[i];
                if (idx == 0) std::snprintf(left, sizeof(left), "%lu分 (%lu)", (unsigned long)r.score, (unsigned long)r.extra);
                else if (idx == 1) std::snprintf(left, sizeof(left), "第%lu关 %s", (unsigned long)r.score, r.extra ? "过" : "败");
                else if (idx == 2) std::snprintf(left, sizeof(left), "%lu分 (%lu节)", (unsigned long)r.score, (unsigned long)r.extra);
                else if (idx == 3) std::snprintf(left, sizeof(left), "均%lums", (unsigned long)r.score);
                else std::snprintf(left, sizeof(left), "%lux%lu %lu.%02lus", (unsigned long)r.extra, (unsigned long)r.extra, (unsigned long)(r.score / 100), (unsigned long)(r.score % 100));
                fmt_time(r.ts, right, sizeof(right));
            }

            lv_obj_t *ll = lv_label_create(row);
            lv_obj_set_style_text_font(ll, &font_ui_14, 0);
            lv_obj_set_style_text_color(ll, col(t.text), 0);
            lv_obj_set_width(ll, 106);
            lv_label_set_long_mode(ll, LV_LABEL_LONG_DOT);
            lv_label_set_text(ll, left);
            lv_obj_align(ll, LV_ALIGN_LEFT_MID, 24, 0);

            lv_obj_t *rl = lv_label_create(row);
            lv_obj_set_style_text_font(rl, &font_ui_14, 0);
            lv_obj_set_style_text_color(rl, col(t.text_sub), 0);
            lv_label_set_text(rl, right);
            lv_obj_align(rl, LV_ALIGN_RIGHT_MID, -10, 0);
        }

        lv_obj_t *clr = make_btn_pill(list, 0, 0, 126, 48, "按住清空", 0x3A161F, watch_ui::C_CORAL, nullptr, nullptr);
        lv_obj_add_event_cb(clr, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
            if (!self) return;
            watch_game::clear_game(static_cast<watch_game::GameId>(self->record_detail_idx_));
            self->open_view(View::RecordDetail);
        }, LV_EVENT_LONG_PRESSED, this);
        lv_obj_add_flag(clr, LV_OBJ_FLAG_SCROLL_CHAIN);
    }
}

/* ============================================================================
 * 2048
 * ========================================================================== */

void ScreenGame::build_2048_view()
{
    add_back_button();
    make_top_pill(sub_view_, "0 · 最高 0", kGameDomeTints[0], kGameAccents[0], &g2048_score_lbl_);
    make_hud_icon_btn(sub_view_, 256, 39, WI_REFRESH, kGameAccents[0], [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e))) self->reset_2048();
    }, this);

    lv_obj_t *board = lv_obj_create(sub_view_);
    watch_ui::style_card(board, 0x0A101C, 22, 0);
    lv_obj_set_size(board, 228, 228);
    lv_obj_set_pos(board, 66, 78);
    lv_obj_set_style_border_width(board, 1, 0);
    lv_obj_set_style_border_color(board, col(0x1E3A5F), 0);

    constexpr int kCell = 50;
    constexpr int kGap = 4;
    constexpr int kPad = 7;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            lv_obj_t *cell = lv_obj_create(board);
            watch_ui::style_card(cell, tile_bg_2048(0), 13, 0);
            lv_obj_set_size(cell, kCell, kCell);
            lv_obj_set_pos(cell, kPad + c * (kCell + kGap), kPad + r * (kCell + kGap));

            lv_obj_t *lbl = lv_label_create(cell);
            lv_obj_set_style_text_font(lbl, &font_ui_20, 0);
            lv_obj_set_style_text_color(lbl, col(0xFFFFFF), 0);
            lv_label_set_text(lbl, "");
            lv_obj_center(lbl);
            g2048_cells_[r][c] = cell;
            g2048_lbls_[r][c] = lbl;
        }
    }

    g2048_over_pill_ = watch_ui::create_solid_pill(sub_view_, "游戏结束", 0x3A111D, watch_ui::C_CORAL, 118, 34);
    lv_obj_set_style_border_width(g2048_over_pill_, 1, 0);
    lv_obj_set_style_border_color(g2048_over_pill_, col(watch_ui::C_CORAL), 0);
    lv_obj_align(g2048_over_pill_, LV_ALIGN_CENTER, 0, 8);
    lv_obj_add_flag(g2048_over_pill_, LV_OBJ_FLAG_HIDDEN);

    reset_2048();
}

void ScreenGame::save_2048()
{
    if (!g2048_recorded_ && g2048_score_ > 0) {
        int max_t = 0;
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) max_t = std::max(max_t, g2048_board_[r][c]);
        watch_game::record_2048(static_cast<uint32_t>(g2048_score_), static_cast<uint32_t>(max_t));
        g2048_recorded_ = true;
    }
}

void ScreenGame::reset_2048()
{
    save_2048();
    std::memset(g2048_board_, 0, sizeof(g2048_board_));
    std::memset(g2048_merged_, 0, sizeof(g2048_merged_));
    g2048_score_ = 0;
    g2048_over_ = false;
    g2048_recorded_ = false;
    if (g2048_over_pill_) lv_obj_add_flag(g2048_over_pill_, LV_OBJ_FLAG_HIDDEN);
    spawn_2048_tile();
    spawn_2048_tile();
    render_2048();
}

void ScreenGame::spawn_2048_tile()
{
    int empty[16][2];
    int n = 0;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            if (g2048_board_[r][c] == 0) { empty[n][0] = r; empty[n][1] = c; ++n; }
    if (n == 0) return;
    const int pick = static_cast<int>(esp_random() % n);
    g2048_board_[empty[pick][0]][empty[pick][1]] = ((esp_random() % 10) == 0) ? 4 : 2;
}

bool ScreenGame::slide_2048(int dir)
{
    bool moved = false;
    for (int i = 0; i < 4; ++i) {
        int line[4];
        for (int k = 0; k < 4; ++k) {
            const int r = (dir == 0 || dir == 1) ? i : (dir == 2 ? k : 3 - k);
            const int c = (dir == 2 || dir == 3) ? i : (dir == 0 ? k : 3 - k);
            line[k] = g2048_board_[r][c];
        }
        int comp[4] = {0, 0, 0, 0};
        bool mflag[4] = {false, false, false, false};
        int out = 0;
        for (int k = 0; k < 4; ++k) {
            if (line[k] == 0) continue;
            if (out > 0 && comp[out - 1] == line[k]) {
                comp[out - 1] *= 2;
                g2048_score_ += comp[out - 1];
                comp[out - 1] = -comp[out - 1];
                mflag[out - 1] = true;
            } else {
                comp[out++] = line[k];
            }
        }
        for (int k = 0; k < 4; ++k) {
            const int val = std::abs(comp[k]);
            const int r = (dir == 0 || dir == 1) ? i : (dir == 2 ? k : 3 - k);
            const int c = (dir == 2 || dir == 3) ? i : (dir == 0 ? k : 3 - k);
            if (g2048_board_[r][c] != val) moved = true;
            g2048_board_[r][c] = val;
            if (mflag[k]) g2048_merged_[r][c] = true;
        }
    }
    return moved;
}

bool ScreenGame::can_move_2048() const
{
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (g2048_board_[r][c] == 0) return true;
            if (c < 3 && g2048_board_[r][c] == g2048_board_[r][c + 1]) return true;
            if (r < 3 && g2048_board_[r][c] == g2048_board_[r + 1][c]) return true;
        }
    }
    return false;
}

void ScreenGame::render_2048()
{
    const auto best = std::max<uint32_t>(watch_game::snapshot().games[0].best, static_cast<uint32_t>(g2048_score_));
    if (g2048_score_lbl_) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%d · 最高 %lu", g2048_score_, static_cast<unsigned long>(best));
        lv_label_set_text(g2048_score_lbl_, buf);
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            const int v = g2048_board_[r][c];
            if (!g2048_cells_[r][c] || !g2048_lbls_[r][c]) continue;
            lv_obj_t *cell = g2048_cells_[r][c];
            lv_obj_set_style_bg_color(cell, col(tile_bg_2048(v)), 0);
            const bool merged = g2048_merged_[r][c];
            if (merged) {
                if (v == 2048) lv_label_set_text(g2048_score_lbl_, "达成 2048");
                // Highlight the merged cell until the next move. A second swipe
                // can reuse this slot before LVGL finishes an opacity tween.
                lv_obj_set_style_border_width(cell, 2, 0);
                lv_obj_set_style_border_color(cell, col(0xFDE047), 0);
                lv_obj_set_style_border_opa(cell, 230, 0);
            } else {
                lv_obj_set_style_border_width(cell, v >= 4 ? 1 : 0, 0);
                lv_obj_set_style_border_color(cell, col(0xFFFFFF), 0);
                lv_obj_set_style_border_opa(cell, v >= 128 ? 95 : 42, 0);
            }
            lv_obj_set_style_text_color(g2048_lbls_[r][c], col(tile_fg_2048(v)), 0);
            lv_obj_set_style_text_font(g2048_lbls_[r][c], v >= 1000 ? &font_ui_14 : &font_ui_20, 0);
            if (v == 0) {
                lv_label_set_text(g2048_lbls_[r][c], "");
            } else {
                char nb[12];
                std::snprintf(nb, sizeof(nb), "%d", v);
                lv_label_set_text(g2048_lbls_[r][c], nb);
            }
        }
    }
    if (g2048_over_pill_) {
        if (g2048_over_) lv_obj_remove_flag(g2048_over_pill_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(g2048_over_pill_, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ============================================================================
 * 1. Orbit Pin (见缝插针 — Core Pin Counter + Launch Queue + Hit Shockwave + Level Picker)
 * ========================================================================== */

void ScreenGame::build_pin_view()
{

    lv_obj_t *tap_bg = lv_obj_create(sub_view_);
    lv_obj_remove_style_all(tap_bg);
    lv_obj_set_size(tap_bg, 360, 360);
    lv_obj_set_pos(tap_bg, 0, 0);
    lv_obj_add_flag(tap_bg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(tap_bg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(tap_bg, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        if (!self || self->active_view_ != View::Pin || self->pin_picker_modal_ != nullptr) return;
        self->fire_pin();
    }, LV_EVENT_SHORT_CLICKED, this);

    if (!make_canvas(sub_view_, kPinSize, kStageTop, pin_canvas_, pin_buf_, kPinHeight)) {
        add_back_button();
        return;
    }

    /* Bold remaining-pin counter centered right inside the spinning core sphere! */
    pin_result_ = watch_ui::create_solid_pill(sub_view_, "", kGameDomeTints[1], 0xFFFFFF, 144, 34);
    lv_obj_align(pin_result_, LV_ALIGN_TOP_MID, 0, 285);
    lv_obj_remove_flag(pin_result_, LV_OBJ_FLAG_CLICKABLE);
    pin_core_lbl_ = lv_label_create(sub_view_);
    lv_obj_set_style_text_font(pin_core_lbl_, &font_ui_20, 0);
    lv_obj_set_style_text_color(pin_core_lbl_, col(0xFFFFFF), 0);
    lv_obj_set_style_text_align(pin_core_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(pin_core_lbl_, 56);
    lv_obj_set_pos(pin_core_lbl_, 180 - 28, kStageTop + kPinCY - 12);
    lv_obj_remove_flag(pin_core_lbl_, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(pin_core_lbl_, "6");

    add_back_button();
    make_top_pill(sub_view_, "第 1 关", kGameDomeTints[1], kGameAccents[1], &pin_lv_lbl_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e))) self->open_pin_picker();
    }, this, 122);
    make_hud_icon_btn(sub_view_, 256, 39, WI_REFRESH, kGameAccents[1], [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        if (self) self->start_pin_level(self->pin_level_);
    }, this);

    start_pin_level(static_cast<int>(watch_game::pin_last_level()));

    game_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenGame *>(lv_timer_get_user_data(tm));
        if (self && self->active_view_ == View::Pin) self->tick_pin();
    }, kPinStepUs / 1000, this);
}

void ScreenGame::open_pin_picker()
{
    if (pin_picker_modal_ || !sub_view_) return;
    const auto &t = watch_ui::theme();
    const int best_cleared = static_cast<int>(watch_game::snapshot().games[1].best);
    const int unlocked = std::clamp(std::max(best_cleared + 1, std::max(pin_level_, static_cast<int>(watch_game::pin_last_level()))), 1, 12);

    pin_picker_modal_ = lv_obj_create(sub_view_);
    lv_obj_remove_style_all(pin_picker_modal_);
    lv_obj_set_size(pin_picker_modal_, 360, 360);
    lv_obj_set_pos(pin_picker_modal_, 0, 0);
    lv_obj_set_style_bg_color(pin_picker_modal_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(pin_picker_modal_, 195, 0);
    lv_obj_add_flag(pin_picker_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(pin_picker_modal_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    lv_obj_add_event_cb(pin_picker_modal_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        if (self && lv_event_get_target(e) == self->pin_picker_modal_) self->close_pin_picker();
    }, LV_EVENT_SHORT_CLICKED, this);

    lv_obj_t *card = lv_obj_create(pin_picker_modal_);
    watch_ui::style_card(card, t.surface_hi, 26, 0);
    lv_obj_set_size(card, 236, 206);
    lv_obj_center(card);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, col(kGameAccents[1]), 0);
    lv_obj_set_style_border_opa(card, 150, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(card);
    lv_obj_set_style_text_font(hdr, &font_ui_14, 0);
    lv_obj_set_style_text_color(hdr, col(t.text), 0);
    lv_label_set_text(hdr, "选择关卡");
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 12);

    constexpr int kBW = 48, kBH = 48, kGap = 5;
    constexpr int kX0 = (236 - (4 * kBW + 3 * kGap)) / 2;
    constexpr int kY0 = 42;
    for (int i = 0; i < 12; ++i) {
        const int lv = i + 1;
        const int r = i / 4;
        const int c = i % 4;
        const bool is_cur = (lv == pin_level_);
        const bool can_pick = (lv <= unlocked);
        const uint32_t bg = is_cur ? kGameAccents[1] : (can_pick ? t.surface : 0x11151E);
        const uint32_t fg = is_cur ? 0x1A050B : (can_pick ? t.text : 0x475569);
        char nb[8];
        std::snprintf(nb, sizeof(nb), "%d", lv);
        lv_obj_t *b = make_btn_pill(card, kX0 + c * (kBW + kGap), kY0 + r * (kBH + kGap), kBW, kBH,
                                    nb, bg, fg, nullptr, nullptr);
        if (can_pick) {
            lv_obj_set_user_data(b, reinterpret_cast<void *>(static_cast<intptr_t>(lv)));
            lv_obj_add_event_cb(b, [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
                auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
                if (!self || !btn) return;
                const int target_lv = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
                self->close_pin_picker();
                self->start_pin_level(target_lv);
            }, LV_EVENT_SHORT_CLICKED, this);
        } else {
            lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
        }
    }
}

void ScreenGame::close_pin_picker()
{
    if (pin_picker_modal_) {
        lv_obj_delete(pin_picker_modal_);
        pin_picker_modal_ = nullptr;
        pin_update_us_ = esp_timer_get_time();  // The picker pauses the round.
    }
}

void ScreenGame::start_pin_level(int lv)
{
    if (!pin_buf_ || !pin_canvas_) return;
    std::fill_n(pin_buf_, kPinSize * kPinHeight, canvas_background(sub_view_));
    lv_obj_invalidate(pin_canvas_);
    pin_level_ = std::clamp(lv, 1, 12);
    watch_game::set_pin_last_level(static_cast<uint8_t>(pin_level_));
    pin_state_ = 0;
    lv_obj_add_flag(pin_result_, LV_OBJ_FLAG_HIDDEN);
    pin_flash_ = 0;
    pin_flying_ = false;
    pin_fly_y_ = 0.0f;
    pin_shake_ = 0;
    pin_hit_ring_ = 0;
    pin_angle_ = 0.0f;
    pin_flight_us_ = pin_effect_us_ = 0;
    pin_remaining_ = 5 + pin_level_;
    const int pre_pins = std::min(7, 1 + (pin_level_ + 1) / 2);
    const float base_spd = 0.028f + pin_level_ * 0.0040f;
    pin_speed_ = (pin_level_ % 2 == 0) ? -base_spd : base_spd;
    pin_stuck_.clear();
    for (int i = 0; i < pre_pins; ++i) {
        pin_stuck_.push_back(kTwoPi * i / pre_pins);
    }
    if (pin_lv_lbl_) {
        char b[48];
        std::snprintf(b, sizeof(b), "第 %d 关", pin_level_);
        lv_label_set_text(pin_lv_lbl_, b);
    }
    if (pin_core_lbl_) {
        char b[16];
        std::snprintf(b, sizeof(b), "%d", pin_remaining_);
        lv_label_set_text(pin_core_lbl_, b);
        lv_obj_set_style_text_color(pin_core_lbl_, col(0xFFFFFF), 0);
    }
    render_pin();
    pin_update_us_ = esp_timer_get_time();
}

void ScreenGame::fire_pin()
{
    if (!pin_buf_ || pin_picker_modal_) return;
    if (pin_state_ == 1) {
        start_pin_level((pin_level_ % 12) + 1);
        return;
    }
    if (pin_state_ == 2) {
        start_pin_level(pin_level_);
        return;
    }
    // Do not charge a new shot for time elapsed before the tap. If the last
    // shot ended the round between frames, this tap must not skip the result.
    advance_pin(esp_timer_get_time());
    if (pin_state_ != 0) {
        render_pin();
        return;
    }
    if (pin_flying_) return;
    pin_flying_ = true;
    pin_flight_us_ = 0;
    pin_fly_y_ = static_cast<float>(kLaunchY);
}

void ScreenGame::tick_pin()
{
    if (pin_picker_modal_ != nullptr || (pin_state_ != 0 && pin_flash_ == 0)) return;
    advance_pin(esp_timer_get_time());
    render_pin();
}

void ScreenGame::advance_pin(int64_t now)
{
    // Treat a long suspension as a pause, not hundreds of invisible steps.
    const int64_t elapsed = now - pin_update_us_;
    pin_update_us_ = now;
    if (elapsed <= 0) return;
    int remaining = elapsed > 8 * kPinStepUs ? kPinStepUs : static_cast<int>(elapsed);
    while (remaining > 0) {
        int dt = std::min(remaining, kPinStepUs);
        if (pin_flying_) dt = std::min(dt, kPinFlightUs - pin_flight_us_);
        remaining -= dt;
        pin_effect_us_ += dt;
        if (pin_effect_us_ >= kPinStepUs) {
            pin_effect_us_ -= kPinStepUs;
            if (pin_flash_ > 0) --pin_flash_;
            if (pin_shake_ > 0) --pin_shake_;
            if (pin_hit_ring_ > 0) --pin_hit_ring_;
        }
        if (pin_state_ != 0) continue;
        float spd = pin_speed_ * (float(dt) / kPinStepUs);
        if (pin_level_ >= 7) {
            // Preserve the level's angular modulation across uneven timer intervals.
            const float mid = pin_angle_ + 0.5f * spd * (1.0f + 0.26f * std::sin(2.0f * pin_angle_));
            spd *= 1.0f + 0.26f * std::sin(2.0f * mid);
        }
        pin_angle_ = wrap_angle(pin_angle_ + spd);

        if (pin_flying_) {
            constexpr float kTargetY = static_cast<float>(kPinCY + 84);
            pin_flight_us_ += dt;
            pin_fly_y_ = kLaunchY - (kLaunchY - kTargetY) * (float(pin_flight_us_) / kPinFlightUs);
            if (pin_flight_us_ == kPinFlightUs) {
                pin_flying_ = false;
                pin_effect_us_ = 0;
                const float target_rel = wrap_angle(kPi * 0.5f - pin_angle_);
                bool crashed = false;
                for (float a : pin_stuck_) {
                    if (angle_diff(a, target_rel) < 0.16f) { crashed = true; break; }
                }
                if (crashed) {
                    pin_state_ = 2;
                    pin_flash_ = 14;
                    pin_shake_ = 8;
                    if (pin_core_lbl_) lv_label_set_text(pin_core_lbl_, "X");
                    watch_game::record_pin(static_cast<uint32_t>(pin_level_), false);
                } else {
                    pin_stuck_.push_back(target_rel);
                    --pin_remaining_;
                    pin_shake_ = 3;
                    pin_hit_ring_ = 7;
                    if (pin_core_lbl_) {
                        char b[16];
                        if (pin_remaining_ <= 0) std::snprintf(b, sizeof(b), "OK");
                        else std::snprintf(b, sizeof(b), "%d", pin_remaining_);
                        lv_label_set_text(pin_core_lbl_, b);
                    }
                    if (pin_remaining_ <= 0) {
                        pin_state_ = 1;
                        pin_flash_ = 16;
                        watch_game::record_pin(static_cast<uint32_t>(pin_level_), true);
                        watch_game::set_pin_last_level(static_cast<uint8_t>((pin_level_ % 12) + 1));
                    }
                }
            }
        }
        if (pin_state_ != 0) {
            lv_label_set_text(lv_obj_get_child(pin_result_, 0),
                pin_state_ == 2 ? "点击重试" : (pin_level_ == 12 ? "全部通关 · 再玩" : "点击下一关"));
            lv_obj_set_style_bg_color(pin_result_, col(pin_state_ == 2 ? 0x6B1D32 : 0x116044), 0);
            lv_obj_remove_flag(pin_result_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ScreenGame::render_pin()
{
    if (!pin_buf_ || !pin_canvas_) return;
    const uint16_t bg = canvas_background(sub_view_);
    // Cover both frames of the shake and the last frame of a fading shockwave.
    const int extent = pin_flash_ || pin_state_ != 0 ? 104 : 94;
    buf_rect(pin_buf_, kPinSize, kPinHeight, kPinSize / 2 - extent, kPinCY - extent, extent * 2 + 1,
             extent * 2 + 1, bg);
    buf_rect(pin_buf_, kPinSize, kPinHeight, kPinSize / 2 - 9, kPinCY + 94, 19, kPinHeight, bg);

    const int shake_y = (pin_shake_ > 0) ? ((pin_shake_ & 1) ? -2 : 2) : 0;
    const int cx = kPinSize / 2;
    const int cy = kPinCY + shake_y;
    constexpr int kCoreR = 35;
    constexpr int kPinLen = 84;
    if (pin_flash_ > 0)
        buf_ring(pin_buf_, kPinSize, kPinHeight, cx, cy, 100, 97, rgb565(pin_state_ == 2 ? 0xFB7185 : 0x4ADE80),
                 pin_flash_ * 14);

    if (pin_core_lbl_) {
        lv_obj_set_y(pin_core_lbl_, kStageTop + cy - 12);
    }

    /* Subtle orbit track ring */
    buf_ring(pin_buf_, kPinSize, kPinHeight, cx, cy, kPinLen + 1, kPinLen, rgb565(0x283248));

    /* Expanding shockwave halo on clean pin stick */
    if (pin_hit_ring_ > 0) {
        const int prog = 7 - pin_hit_ring_;
        const int rr = kCoreR + 4 + prog * 6;
        const uint8_t opa = static_cast<uint8_t>(std::max(30, pin_hit_ring_ * 32));
        buf_ring(pin_buf_, kPinSize, kPinHeight, cx, cy, rr + 2, rr, rgb565(0xFDE047), opa);
    }

    const uint16_t stem_col = rgb565(0xE2E8F0);
    const uint16_t head_col = rgb565(pin_state_ == 2 ? 0xEF4444 : (pin_state_ == 1 ? 0x22C55E : 0xFB7185));
    const uint16_t head_hi = rgb565(pin_state_ == 2 ? 0xFCA5A5 : (pin_state_ == 1 ? 0x86EFAC : 0xFECDD3));
    for (float rel : pin_stuck_) {
        const float ang = pin_angle_ + rel;
        const float dx = std::cos(ang), dy = std::sin(ang);
        const float x1 = cx + dx * kPinLen, y1 = cy + dy * kPinLen;
        buf_line(pin_buf_, kPinSize, kPinHeight, cx + dx * (kCoreR - 1), cy + dy * (kCoreR - 1), x1, y1, stem_col,
                 2.6f);
        buf_circle(pin_buf_, kPinSize, kPinHeight, x1, y1, 6, head_col);
        buf_circle(pin_buf_, kPinSize, kPinHeight, x1 - 2, y1 - 2, 2, head_hi);
    }

    /* Sculpted glossy spinning core sphere */
    const uint32_t core_base = (pin_state_ == 2) ? 0xDC2626 : ((pin_state_ == 1) ? 0x16A34A : 0x22172E);
    const uint32_t core_rim = (pin_state_ == 2) ? 0xFCA5A5 : ((pin_state_ == 1) ? 0x86EFAC : kGameAccents[1]);
    buf_circle(pin_buf_, kPinSize, kPinHeight, cx, cy, kCoreR, rgb565(core_base));
    buf_ring(pin_buf_, kPinSize, kPinHeight, cx, cy, kCoreR, kCoreR - 4, rgb565(core_rim));
    buf_circle(pin_buf_, kPinSize, kPinHeight, cx - 12, cy - 12, 8,
               blend565(rgb565(core_base), rgb565(0xFFFFFF), 48));

    /* Orbiting timing marker jewel on outer core rim */
    const float mx = cx + std::cos(pin_angle_) * 26.0f;
    const float my = cy + std::sin(pin_angle_) * 26.0f;
    buf_circle(pin_buf_, kPinSize, kPinHeight, mx, my, 3, rgb565(0xFDE047));

    /* Multi-bead classic bottom launch queue */
    if (pin_state_ == 0 && pin_remaining_ > 0) {
        const int py = pin_flying_ ? static_cast<int>(pin_fly_y_) : (kLaunchY);
        buf_line(pin_buf_, kPinSize, kPinHeight, cx, py - 24, cx, py, rgb565(0xF8FAFC), 2);
        buf_circle(pin_buf_, kPinSize, kPinHeight, cx, py, 8, rgb565(0xF59E0B), 90);
        buf_circle(pin_buf_, kPinSize, kPinHeight, cx, py, 6, rgb565(0xFACC15));
        buf_circle(pin_buf_, kPinSize, kPinHeight, cx - 2, py - 2, 2, rgb565(0xFEF9C3));

        /* Receding queue beads underneath showing remaining supply */
        const int queued = pin_remaining_ - 1;
        if (queued >= 1) buf_circle(pin_buf_, kPinSize, kPinHeight, cx, kPinHeight - 16, 4, rgb565(0x94A3B8), 180);
        if (queued >= 2) buf_circle(pin_buf_, kPinSize, kPinHeight, cx, kPinHeight - 5, 3, rgb565(0x64748B), 120);
    }

    if (pin_state_ == 1 && pin_flash_ > 0) {
        draw_sparkles(pin_buf_, kPinSize, kPinHeight, cx, cy, kCoreR + 12, pin_flash_, 16, rgb565(0x4ADE80),
                      rgb565(0xFDE047));
    }

    invalidate_game_rect(pin_canvas_, cx - extent, kPinCY - extent, 2 * extent + 1, 2 * extent + 1);
    invalidate_game_rect(pin_canvas_, cx - 9, kPinCY + extent + 1, 19, kPinHeight - kPinCY - extent - 1);
}

/* ============================================================================
 * 2. Snake (贪吃蛇 — rounded joints and fruit)
 * ========================================================================== */

void ScreenGame::build_snake_view()
{
    add_back_button();
    make_top_pill(sub_view_, "分 0 · 长 3", kGameDomeTints[2], kGameAccents[2], &snake_pill_lbl_);
    make_hud_icon_btn(sub_view_, 256, 39, WI_REFRESH, kGameAccents[2], [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e))) self->reset_snake();
    }, this);

    auto *frame = lv_obj_create(sub_view_);
    watch_ui::style_card(frame, 0x0A1118, 12, 0);
    lv_obj_remove_flag(frame, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(frame, kSnakeSize + 4, kSnakeSize + 4);
    lv_obj_set_pos(frame, (360 - kSnakeSize) / 2 - 2, 78);
    lv_obj_set_style_border_width(frame, 2, 0);
    lv_obj_set_style_border_color(frame, col(0x22C55E), 0);
    lv_obj_set_style_border_opa(frame, 155, 0);
    lv_obj_set_style_clip_corner(frame, true, 0);
    if (!make_canvas(frame, kSnakeSize, 0, snake_canvas_, snake_buf_)) {
        lv_obj_add_flag(frame, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    snake_hint_lbl_ = watch_ui::create_solid_pill(sub_view_, "滑动转向", 0x10221A, 0x4ADE80, 126, 34);
    lv_obj_set_style_bg_opa(snake_hint_lbl_, 232, 0);
    lv_obj_set_style_border_width(snake_hint_lbl_, 1, 0);
    lv_obj_set_style_border_color(snake_hint_lbl_, col(0x4ADE80), 0);

    reset_snake();

    game_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenGame *>(lv_timer_get_user_data(tm));
        if (self && self->active_view_ == View::Snake) self->tick_snake();
    }, 35, this);
}

void ScreenGame::reset_snake()
{
    if (!snake_buf_) return;
    piece_bounds_ = {0, 0, kSnakeSize - 1, kSnakeSize - 1};
    snake_body_.clear();
    snake_body_.reserve(kSnakeGrid * kSnakeGrid);
    snake_queued_ = -1;
    snake_body_.push_back({6, 7});
    snake_body_.push_back({5, 7});
    snake_body_.push_back({4, 7});
    snake_dir_ = 1;
    snake_next_dir_ = 1;
    snake_score_ = 0;
    snake_bonus_x_ = -1;
    snake_bonus_y_ = -1;
    snake_bonus_ttl_ = 0;
    snake_fx_x_ = -1;
    snake_fx_y_ = -1;
    snake_fx_ticks_ = 0;
    snake_pulse_ = 0;
    snake_started_ = false;
    snake_over_ = false;
    snake_last_step_us_ = esp_timer_get_time();
    place_snake_item(false);
    if (snake_hint_lbl_) {
        lv_obj_align(snake_hint_lbl_, LV_ALIGN_TOP_MID, 0, 242);
        if (lv_obj_t *l = lv_obj_get_child(snake_hint_lbl_, 0)) {
            lv_label_set_text(l, "滑动转向");
            lv_obj_set_style_text_color(l, col(0x4ADE80), 0);
        }
        lv_obj_set_style_bg_color(snake_hint_lbl_, col(0x10221A), 0);
        lv_obj_set_style_border_color(snake_hint_lbl_, col(0x4ADE80), 0);
        lv_obj_remove_flag(snake_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
    if (snake_pill_lbl_) lv_label_set_text(snake_pill_lbl_, "分 0 · 长 3");
    render_snake();
}

bool ScreenGame::place_snake_item(bool bonus)
{
    constexpr int cells = kSnakeGrid * kSnakeGrid;
    int free = cells - static_cast<int>(snake_body_.size());
    if (free <= 0) return false;
    // Convert a lone bonus to permanent food rather than stranding a full board.
    if (!bonus && free == 1) {
        snake_bonus_x_ = snake_bonus_y_ = -1;
        snake_bonus_ttl_ = 0;
    }
    bool occupied[cells]{};
    for (auto [x, y] : snake_body_) occupied[y * kSnakeGrid + x] = true;
    const int x = bonus ? snake_food_x_ : snake_bonus_x_;
    const int y = bonus ? snake_food_y_ : snake_bonus_y_;
    if (x >= 0) {
        occupied[y * kSnakeGrid + x] = true;
        if (--free <= 0) return false;
    }
    int pick = static_cast<int>(esp_random() % free);
    for (int i = 0; i < cells; ++i) {
        if (occupied[i] || pick-- != 0) continue;
        (bonus ? snake_bonus_x_ : snake_food_x_) = i % kSnakeGrid;
        (bonus ? snake_bonus_y_ : snake_food_y_) = i / kSnakeGrid;
        if (bonus) snake_bonus_ttl_ = 28;
        return true;
    }
    return false;
}

void ScreenGame::tick_snake()
{
    ++snake_pulse_;
    bool need_fx_redraw = false;
    if (snake_fx_ticks_ > 0) {
        --snake_fx_ticks_;
        need_fx_redraw = true;
    }
    if (!snake_started_ || snake_over_) {
        if (need_fx_redraw) render_snake();
        return;
    }

    const int64_t step_ms = std::max<int64_t>(210, 300 - static_cast<int64_t>(snake_score_) * 3);
    const int64_t now = esp_timer_get_time();
    if (now - snake_last_step_us_ < step_ms * 1000) {
        if (need_fx_redraw || (snake_bonus_x_ >= 0 && (snake_pulse_ % 4 == 0))) render_snake();
        return;
    }
    snake_last_step_us_ = now;

    snake_dir_ = snake_next_dir_;
    if (snake_queued_ >= 0) {
        snake_next_dir_ = snake_queued_;
        snake_queued_ = -1;
    }
    auto head = snake_body_.front();
    if (snake_dir_ == 0) --head.first;
    else if (snake_dir_ == 1) ++head.first;
    else if (snake_dir_ == 2) --head.second;
    else ++head.second;

    const bool hit_wall = (head.first < 0 || head.first >= kSnakeGrid || head.second < 0 || head.second >= kSnakeGrid);
    bool hit_self = false;
    for (size_t i = 0; i + 1 < snake_body_.size(); ++i) {
        if (snake_body_[i] == head) { hit_self = true; break; }
    }
    if (hit_wall || hit_self) {
        snake_over_ = true;
        lv_obj_align(snake_hint_lbl_, LV_ALIGN_CENTER, 0, 8);
        watch_game::record_snake(static_cast<uint32_t>(snake_score_), static_cast<uint32_t>(snake_body_.size()));
        if (snake_hint_lbl_) {
            char eb[32];
            std::snprintf(eb, sizeof(eb), "本局 %d 分", snake_score_);
            if (lv_obj_t *l = lv_obj_get_child(snake_hint_lbl_, 0)) {
                lv_label_set_text(l, eb);
                lv_obj_set_style_text_color(l, col(watch_ui::C_CORAL), 0);
            }
            lv_obj_set_style_bg_color(snake_hint_lbl_, col(0x301018), 0);
            lv_obj_set_style_border_color(snake_hint_lbl_, col(watch_ui::C_CORAL), 0);
            lv_obj_remove_flag(snake_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
        render_snake();
        return;
    }

    snake_body_.insert(snake_body_.begin(), head);
    bool ate = false;
    if (head.first == snake_food_x_ && head.second == snake_food_y_) {
        ++snake_score_;
        ate = true;
        snake_fx_x_ = head.first;
        snake_fx_y_ = head.second;
        snake_fx_ticks_ = 7;
        if (!place_snake_item(false)) {
            snake_food_x_ = snake_food_y_ = -1;
            snake_over_ = true;
            lv_label_set_text(lv_obj_get_child(snake_hint_lbl_, 0), "满盘通关");
            lv_obj_remove_flag(snake_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
            watch_game::record_snake(snake_score_, snake_body_.size());
        }
    } else if (snake_bonus_x_ >= 0 && head.first == snake_bonus_x_ && head.second == snake_bonus_y_) {
        snake_score_ += 3;
        ate = true;
        snake_fx_x_ = head.first;
        snake_fx_y_ = head.second;
        snake_fx_ticks_ = 9;
        snake_bonus_x_ = snake_bonus_y_ = -1;
        snake_bonus_ttl_ = 0;
    }

    if (snake_bonus_ttl_ > 0 && --snake_bonus_ttl_ == 0) snake_bonus_x_ = snake_bonus_y_ = -1;
    if (ate) {
        if (!snake_over_ && snake_score_ % 5 == 0 && snake_bonus_x_ < 0) place_snake_item(true);
        if (snake_pill_lbl_) {
            char b[48];
            std::snprintf(b, sizeof(b), "分 %d · 长 %u", snake_score_, static_cast<unsigned>(snake_body_.size()));
            lv_label_set_text(snake_pill_lbl_, b);
        }
    } else {
        snake_body_.pop_back();
    }
    render_snake();
}

void ScreenGame::render_snake()
{
    if (!snake_buf_ || !snake_canvas_) return;
    // Retain the checkerboard outside the old and new footprints. This also
    // restores halo pixels on expiry and the old tail on a turn.
    constexpr int w = kSnakeSize;
    lv_area_t next{w, w, -1, -1};
    auto include = [&](int x, int y, int radius) {
        if (x < 0 || y < 0) return;
        x = x * kSnakeCell + 8;
        y = y * kSnakeCell + 8;
        next.x1 = std::min<int>(next.x1, std::max(0, x - radius));
        next.y1 = std::min<int>(next.y1, std::max(0, y - radius));
        next.x2 = std::max<int>(next.x2, std::min(w - 1, x + radius));
        next.y2 = std::max<int>(next.y2, std::min(w - 1, y + radius));
    };
    for (const auto &seg : snake_body_) include(seg.first, seg.second, 9);
    include(snake_food_x_, snake_food_y_, 9);
    include(snake_bonus_x_, snake_bonus_y_, 12);
    if (snake_fx_ticks_) include(snake_fx_x_, snake_fx_y_, 36);
    const lv_area_t dirty{std::min(piece_bounds_.x1, next.x1), std::min(piece_bounds_.y1, next.y1),
                          std::max(piece_bounds_.x2, next.x2), std::max(piece_bounds_.y2, next.y2)};
    piece_bounds_ = next;
    const uint16_t colors[] = {rgb565(0x0B1418), rgb565(0x0F1C22)};
    for (int gy = dirty.y1 / kSnakeCell; gy <= dirty.y2 / kSnakeCell; ++gy) {
        for (int gx = dirty.x1 / kSnakeCell; gx <= dirty.x2 / kSnakeCell; ++gx) {
            buf_rect(snake_buf_, w, w, gx * kSnakeCell, gy * kSnakeCell, kSnakeCell, kSnakeCell,
                     colors[(gx + gy) & 1]);
        }
    }

    auto dot = [&](float x, float y, float r, uint32_t color) {
        buf_circle(snake_buf_, w, w, x, y, r, rgb565(color));
    };
    if (snake_bonus_x_ >= 0 && snake_bonus_y_ >= 0) {
        const float x = snake_bonus_x_ * kSnakeCell + 7.5f, y = snake_bonus_y_ * kSnakeCell + 7.5f;
        buf_circle(snake_buf_, w, w, x, y, 9 + ((snake_pulse_ / 4) & 1) * 2, rgb565(0xFACC15), 75);
        for (int k = 0; k < 5; ++k) {
            const float a = k * kTwoPi / 5 - kPi / 2;
            buf_line(snake_buf_, w, w, x, y, x + 6 * std::cos(a), y + 6 * std::sin(a), rgb565(0xFFCD32), 3);
        }
        dot(x, y, 4, 0xFFDA36);
        dot(x - 1, y - 1, 1.65f, 0xFFF4BB);
    }
    if (snake_food_x_ >= 0) {
        const float x = snake_food_x_ * kSnakeCell + 7.5f, y = snake_food_y_ * kSnakeCell + 8.5f;
        buf_ellipse(snake_buf_, w, w, x + 2.4f, y - 6.2f, 2.8f, 1.45f, rgb565(0x74EF98));
        dot(x, y + .6f, 6.1f, 0xC8264D);
        dot(x - 1.9f, y - .7f, 4.65f, 0xFF4159);
        dot(x + 1.9f, y - .7f, 4.65f, 0xFF4159);
        dot(x - 2.5f, y - 2, 1.4f, 0xFFDCCC);
    }

    // A round spine follows adjacent cells. Draw the eyes in the direction
    // of movement, including the first frame after a turn.
    for (size_t i = snake_body_.size(); i-- > 0;) {
        const auto &seg = snake_body_[i];
        const float x = seg.first * kSnakeCell + 7.5f, y = seg.second * kSnakeCell + 7.5f;
        if (i) {
            const auto &prev = snake_body_[i - 1];
            const float mx = x + (prev.first - seg.first) * 8;
            const float my = y + (prev.second - seg.second) * 8;
            dot(mx, my, 6.35f, 0x259757);
            dot(mx, my - .65f, 5.65f, 0x38C773);
        }
        const float r = !i ? 8.f : (i + 1 == snake_body_.size() ? 5.25f : 7.2f);
        dot(x, y, r, 0x188550);
        dot(x, y - .85f, r - .85f, !i ? 0x48E581 : 0x37CF75);
        if (i) {
            buf_ellipse(snake_buf_, w, w, x - 1, y - r * .55f, r * .56f, 1.25f, rgb565(0x80EFA2), 210);
        } else {
            const int dx = snake_dir_ == 0 ? -1 : int(snake_dir_ == 1);
            const int dy = snake_dir_ == 2 ? -1 : int(snake_dir_ == 3);
            for (int side : {-1, 1}) {
                const float ex = x + dx * 2 + side * dy * 3.25f, ey = y + dy * 2 + side * dx * 3.25f;
                dot(ex, ey, 2.85f, 0xFFFFFF);
                dot(ex + dx * .65f, ey + dy * .65f, 1.7f, 0x07283B);
                dot(ex - .4f, ey - .6f, .65f, 0xFFFFFF);
            }
        }
    }
    if (snake_fx_ticks_ > 0 && snake_fx_x_ >= 0) {
        draw_sparkles(snake_buf_, kSnakeSize, kSnakeSize, snake_fx_x_ * kSnakeCell + kSnakeCell / 2,
                      snake_fx_y_ * kSnakeCell + kSnakeCell / 2, 4, snake_fx_ticks_, 9, rgb565(0xFDE047),
                      rgb565(0x4ADE80));
    }

    invalidate_game_rect(snake_canvas_, dirty.x1, dirty.y1, dirty.x2 - dirty.x1 + 1, dirty.y2 - dirty.y1 + 1);
}

/* ============================================================================
 * 3. Reflex Ring (极速反应 — Glowing Orbital Dial Progress Arc + Illuminated Core Pads)
 * ========================================================================== */

void ScreenGame::build_reflex_view()
{
    add_back_button();
    make_top_pill(sub_view_, "0 / 10", kGameDomeTints[3], kGameAccents[3], &rfx_pill_lbl_);
    make_hud_icon_btn(sub_view_, 256, 39, WI_REFRESH, kGameAccents[3], [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        if (self) { self->reset_reflex(); self->start_reflex_round(); }
    }, this);

    constexpr int kCx = 180;
    constexpr int kCy = 199;
    constexpr int kRad = 99;
    constexpr int kPadD = 48;
    for (int i = 0; i < 8; ++i) {
        const float ang = -kPi * 0.5f + kTwoPi * i / 8.0f;
        const int px = kCx + static_cast<int>(std::cos(ang) * kRad) - kPadD / 2;
        const int py = kCy + static_cast<int>(std::sin(ang) * kRad) - kPadD / 2;
        lv_obj_t *pad = lv_obj_create(sub_view_);
        watch_ui::style_card(pad, 0x131C28, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_size(pad, kPadD, kPadD);
        lv_obj_set_pos(pad, px, py);
        lv_obj_set_style_border_width(pad, 2, 0);
        lv_obj_set_style_border_color(pad, col(0x1E2E42), 0);
        lv_obj_add_flag(pad, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(pad, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(pad, [](lv_event_t *e) {
            auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
            auto *p = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (self && p && Display::get_instance().is_click_allowed()) self->tap_reflex_pad(static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(p))));
        }, LV_EVENT_PRESSED, this);

        /* Inner glowing core pip inside every pad */
        lv_obj_t *core = make_dot(pad, 0, 0, 12, 12, LV_RADIUS_CIRCLE, 0x26384E);
        lv_obj_center(core);
        rfx_pads_[i] = pad;
    }

    /* Circular progress arc hugging the center dial */
    rfx_arc_ = lv_arc_create(sub_view_);
    lv_obj_set_size(rfx_arc_, 126, 126);
    lv_obj_set_pos(rfx_arc_, kCx - 63, kCy - 63);
    lv_arc_set_rotation(rfx_arc_, 270);
    lv_arc_set_bg_angles(rfx_arc_, 0, 360);
    lv_arc_set_range(rfx_arc_, 0, 10);
    lv_arc_set_value(rfx_arc_, 0);
    lv_obj_remove_style(rfx_arc_, nullptr, LV_PART_KNOB);
    lv_obj_set_style_arc_width(rfx_arc_, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(rfx_arc_, col(0x162938), LV_PART_MAIN);
    lv_obj_set_style_arc_width(rfx_arc_, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(rfx_arc_, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(rfx_arc_, col(kGameAccents[3]), LV_PART_INDICATOR);
    lv_obj_remove_flag(rfx_arc_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    lv_obj_t *hub = lv_obj_create(sub_view_);
    watch_ui::style_card(hub, 0x0B1E2A, LV_RADIUS_CIRCLE, 0);
    watch_ui::apply_theme_press(hub);
    lv_obj_set_size(hub, 110, 110);
    lv_obj_set_pos(hub, kCx - 55, kCy - 55);
    lv_obj_set_style_border_width(hub, 1, 0);
    lv_obj_set_style_border_color(hub, col(kGameAccents[3]), 0);
    lv_obj_set_style_border_opa(hub, 115, 0);
    lv_obj_add_flag(hub, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(hub, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->rfx_state_ == 0 || self->rfx_state_ == 3) {
            self->reset_reflex();
            self->start_reflex_round();
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    rfx_center_lbl_ = lv_label_create(hub);
    lv_obj_set_style_text_font(rfx_center_lbl_, &font_ui_20, 0);
    lv_obj_set_style_text_color(rfx_center_lbl_, col(kGameAccents[3]), 0);
    lv_label_set_text(rfx_center_lbl_, "开始");
    lv_obj_center(rfx_center_lbl_);

    rfx_sub_lbl_ = lv_label_create(hub);
    lv_obj_set_style_text_font(rfx_sub_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(rfx_sub_lbl_, col(0x94A3B8), 0);
    lv_label_set_text(rfx_sub_lbl_, "");
    lv_obj_align(rfx_sub_lbl_, LV_ALIGN_CENTER, 0, 22);

    reset_reflex();

    game_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenGame *>(lv_timer_get_user_data(tm));
        if (self && self->active_view_ == View::Reflex) self->tick_reflex();
    }, 25, this);
}

void ScreenGame::reset_reflex()
{
    rfx_lit_ = -1;
    rfx_hits_ = 0;
    rfx_total_rounds_ = 10;
    rfx_best_single_ms_ = 0;
    rfx_sum_ms_ = 0;
    rfx_state_ = 0;
    for (int i = 0; i < 8; ++i) {
        if (!rfx_pads_[i]) continue;
        lv_obj_set_style_bg_color(rfx_pads_[i], col(0x131C28), 0);
        lv_obj_set_style_border_color(rfx_pads_[i], col(0x1E2E42), 0);
        if (lv_obj_t *dot = lv_obj_get_child(rfx_pads_[i], 0)) {
            lv_obj_set_style_bg_color(dot, col(0x26384E), 0);
        }
    }
    if (rfx_arc_) lv_arc_set_value(rfx_arc_, 0);
    if (rfx_pill_lbl_) lv_label_set_text(rfx_pill_lbl_, "0 / 10");
    if (rfx_center_lbl_) {
        lv_label_set_text(rfx_center_lbl_, "开始");
        lv_obj_set_style_text_color(rfx_center_lbl_, col(kGameAccents[3]), 0);
        lv_obj_align(rfx_center_lbl_, LV_ALIGN_CENTER, 0, -9);
    }
    if (rfx_sub_lbl_) lv_label_set_text(rfx_sub_lbl_, "点击亮点");
}

void ScreenGame::start_reflex_round()
{
    for (int i = 0; i < 8; ++i) {
        if (!rfx_pads_[i]) continue;
        lv_obj_set_style_bg_color(rfx_pads_[i], col(0x131C28), 0);
        lv_obj_set_style_border_color(rfx_pads_[i], col(0x1E2E42), 0);
        if (lv_obj_t *dot = lv_obj_get_child(rfx_pads_[i], 0)) {
            lv_obj_set_style_bg_color(dot, col(0x26384E), 0);
        }
    }
    rfx_lit_ = -1;
    rfx_state_ = 1;
    const int64_t delay_ms = 420 + static_cast<int64_t>(esp_random() % 1050);
    rfx_next_us_ = esp_timer_get_time() + delay_ms * 1000;
    if (rfx_center_lbl_) {
        lv_label_set_text(rfx_center_lbl_, "...");
        lv_obj_set_style_text_color(rfx_center_lbl_, col(0x94A3B8), 0);
        lv_obj_align(rfx_center_lbl_, LV_ALIGN_CENTER, 0, -9);
    }
    if (rfx_sub_lbl_) lv_label_set_text(rfx_sub_lbl_, "等待亮起");
}

void ScreenGame::tick_reflex()
{
    const int64_t now = esp_timer_get_time();
    if (rfx_state_ == 2 && now - rfx_lit_us_ >= 10000000LL) {
        // A missed target invalidates the attempt, not the completed hits.
        start_reflex_round();
        lv_label_set_text(rfx_sub_lbl_, "超时");
        return;
    }
    if (rfx_state_ != 1) return;
    if (now < rfx_next_us_) return;
    rfx_lit_ = static_cast<int>(esp_random() % 8);
    rfx_lit_us_ = now;
    lv_label_set_text(rfx_sub_lbl_, "点击亮点");
    rfx_state_ = 2;
    if (rfx_pads_[rfx_lit_]) {
        lv_obj_set_style_bg_color(rfx_pads_[rfx_lit_], col(kGameAccents[3]), 0);
        lv_obj_set_style_border_color(rfx_pads_[rfx_lit_], col(0xFEF08A), 0);
        if (lv_obj_t *dot = lv_obj_get_child(rfx_pads_[rfx_lit_], 0)) {
            lv_obj_set_style_bg_color(dot, col(0xFFFFFF), 0);
        }
    }
    if (rfx_center_lbl_) {
        lv_label_set_text(rfx_center_lbl_, "GO!");
        lv_obj_set_style_text_color(rfx_center_lbl_, col(0xFACC15), 0);
    }
}

void ScreenGame::tap_reflex_pad(int idx)
{
    if (idx < 0 || idx >= 8) return;
    if (rfx_state_ == 1) {
        if (rfx_sub_lbl_) lv_label_set_text(rfx_sub_lbl_, "太快");
        return;
    }
    if (rfx_state_ != 2) return;
    if (idx != rfx_lit_) {
        if (rfx_sub_lbl_) lv_label_set_text(rfx_sub_lbl_, "误触");
        return;
    }
    const int64_t elapsed = (esp_timer_get_time() - rfx_lit_us_) / 1000;
    if (elapsed < 50 || elapsed > 9999) {
        start_reflex_round();
        lv_label_set_text(rfx_sub_lbl_, elapsed < 50 ? "太早" : "超时");
        return;
    }
    const int ms = static_cast<int>(elapsed);
    ++rfx_hits_;
    rfx_sum_ms_ += ms;
    if (rfx_best_single_ms_ == 0 || ms < rfx_best_single_ms_) rfx_best_single_ms_ = ms;

    if (rfx_pads_[idx]) lv_obj_set_style_bg_color(rfx_pads_[idx], col(watch_ui::C_GREEN), 0);
    if (rfx_arc_) lv_arc_set_value(rfx_arc_, rfx_hits_);

    char b1[48], b2[28];
    std::snprintf(b1, sizeof(b1), "%d/%d · %dms", rfx_hits_, rfx_total_rounds_, rfx_best_single_ms_);
    if (rfx_pill_lbl_) lv_label_set_text(rfx_pill_lbl_, b1);

    if (rfx_hits_ >= rfx_total_rounds_) {
        rfx_state_ = 3;
        const int avg = static_cast<int>(rfx_sum_ms_ / rfx_hits_);
        watch_game::record_reflex(static_cast<uint32_t>(avg), static_cast<uint32_t>(rfx_hits_),
                                  static_cast<uint32_t>(rfx_best_single_ms_));
        std::snprintf(b2, sizeof(b2), "%dms", avg);
        if (rfx_center_lbl_) {
            lv_label_set_text(rfx_center_lbl_, b2);
            lv_obj_set_style_text_color(rfx_center_lbl_, col(watch_ui::C_GREEN), 0);
            lv_obj_align(rfx_center_lbl_, LV_ALIGN_CENTER, 0, -8);
        }
        if (rfx_sub_lbl_) lv_label_set_text(rfx_sub_lbl_, "平均 · 再来");
        return;
    }

    // Leave the last hit visible for the entire random wait, not one tick.
    start_reflex_round();
    std::snprintf(b2, sizeof(b2), "%dms", ms);
    if (rfx_center_lbl_) {
        lv_label_set_text(rfx_center_lbl_, b2);
        lv_obj_set_style_text_color(rfx_center_lbl_, col(watch_ui::C_GREEN), 0);
    }
}

/* ============================================================================
 * 4. Schulte Grid (舒尔特方格 — Sunken Completed Keys + Instant Wrong-Tap Flash)
 * ========================================================================== */

void ScreenGame::build_schulte_view()
{
    add_back_button();
    make_top_pill(sub_view_, "从 1 开始", kGameDomeTints[4], kGameAccents[4], &sch_pill_lbl_);
    make_hud_icon_btn(sub_view_, 256, 39, WI_REFRESH, kGameAccents[4], [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e))) self->reset_schulte();
    }, this);

    sch_grid_box_ = lv_obj_create(sub_view_);
    watch_ui::style_card(sch_grid_box_, 0x0C0918, 20, 0);
    lv_obj_set_size(sch_grid_box_, 224, 224);
    lv_obj_set_pos(sch_grid_box_, 68, 76);
    lv_obj_set_style_border_width(sch_grid_box_, 2, 0);
    lv_obj_set_style_border_color(sch_grid_box_, col(0x3B2868), 0);

    auto *mode = make_btn_pill(sub_view_, 133, 306, 94, 32, sch_n_ == 3 ? "切到 4x4" : "切到 3x3", kGameAccents[4], 0x160C30, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        if (!self) return;
        self->sch_n_ = (self->sch_n_ == 3) ? 4 : 3;
        if (self->sch_mode_lbl_) lv_label_set_text(self->sch_mode_lbl_, self->sch_n_ == 3 ? "切到 4x4" : "切到 3x3");
        self->reset_schulte();
    }, this, &sch_mode_lbl_);
    lv_obj_set_ext_click_area(mode, 8);

    reset_schulte();

    game_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenGame *>(lv_timer_get_user_data(tm));
        if (self && self->active_view_ == View::Schulte) self->tick_schulte();
    }, 50, this);
}

void ScreenGame::reset_schulte()
{
    if (!sch_grid_box_) return;
    lv_obj_clean(sch_grid_box_);
    const int n = sch_n_;
    const int total = n * n;
    for (int i = 0; i < total; ++i) sch_nums_[i] = static_cast<uint8_t>(i + 1);
    for (int i = total - 1; i > 0; --i) {
        const int j = static_cast<int>(esp_random() % (i + 1));
        std::swap(sch_nums_[i], sch_nums_[j]);
    }
    sch_next_ = 1;
    sch_running_ = false;
    sch_done_ = false;
    sch_start_us_ = 0;
    sch_err_idx_ = -1;
    sch_err_ticks_ = 0;

    const int gap = 4;
    const int cell = n == 3 ? 66 : 49;
    const int pad = (220 - n * cell - gap * (n - 1)) / 2;

    for (int i = 0; i < 16; ++i) sch_cells_[i] = nullptr;
    for (int i = 0; i < total; ++i) {
        const int r = i / n;
        const int c = i % n;
        lv_obj_t *btn = lv_obj_create(sch_grid_box_);
        watch_ui::style_card(btn, 0x221D3D, 13, 0);
        lv_obj_set_size(btn, cell, cell);
        lv_obj_set_pos(btn, pad + c * (cell + gap), pad + r * (cell + gap));
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, col(kGameAccents[4]), 0);
        lv_obj_set_style_border_opa(btn, 110, 0);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(btn, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(btn, [](lv_event_t *e) {
            auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
            auto *b = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (self && b && Display::get_instance().is_click_allowed()) self->tap_schulte_cell(static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(b))));
        }, LV_EVENT_PRESSED, this);

        char nb[8];
        std::snprintf(nb, sizeof(nb), "%u", static_cast<unsigned>(sch_nums_[i]));
        lv_obj_t *l = lv_label_create(btn);
        lv_obj_set_style_text_font(l, &font_ui_20, 0);
        lv_obj_set_style_text_color(l, col(0xF8FAFC), 0);
        lv_label_set_text(l, nb);
        lv_obj_center(l);
        sch_cells_[i] = btn;
    }
    if (sch_pill_lbl_) lv_label_set_text(sch_pill_lbl_, "从 1 开始");
}

void ScreenGame::tap_schulte_cell(int cell_idx)
{
    if (sch_done_ || cell_idx < 0 || cell_idx >= sch_n_ * sch_n_) return;
    if (sch_nums_[cell_idx] != sch_next_) {
        /* Instant coral feedback flash on wrong tap (only for uncompleted cells) */
        if (sch_nums_[cell_idx] > sch_next_ && sch_cells_[cell_idx]) {
            if (sch_err_idx_ >= 0 && sch_err_idx_ < 16 && sch_cells_[sch_err_idx_] && sch_nums_[sch_err_idx_] >= sch_next_) {
                lv_obj_set_style_border_color(sch_cells_[sch_err_idx_], col(kGameAccents[4]), 0);
                lv_obj_set_style_bg_color(sch_cells_[sch_err_idx_], col(0x221D3D), 0);
            }
            sch_err_idx_ = cell_idx;
            sch_err_ticks_ = 4;
            lv_obj_set_style_bg_color(sch_cells_[cell_idx], col(0x3F1422), 0);
            lv_obj_set_style_border_color(sch_cells_[cell_idx], col(watch_ui::C_CORAL), 0);
        }
        return;
    }
    if (!sch_running_) {
        sch_running_ = true;
        sch_start_us_ = esp_timer_get_time();
    }
    if (sch_cells_[cell_idx]) {
        /* Sunken dark-emerald completed state so remaining numbers pop with high contrast */
        lv_obj_set_style_bg_color(sch_cells_[cell_idx], col(0x0E1E18), 0);
        lv_obj_set_style_border_color(sch_cells_[cell_idx], col(0x1E4D38), 0);
        if (lv_obj_t *l = lv_obj_get_child(sch_cells_[cell_idx], 0)) {
            lv_obj_set_style_text_color(l, col(0x2E7D5A), 0);
        }
    }
    ++sch_next_;
    if (sch_next_ > sch_n_ * sch_n_) {
        sch_done_ = true;
        sch_running_ = false;
        const uint32_t cs = static_cast<uint32_t>(std::max<int64_t>(1, (esp_timer_get_time() - sch_start_us_) / 10000));
        watch_game::record_schulte(sch_n_, cs);
        if (sch_pill_lbl_) {
            char b[48];
            std::snprintf(b, sizeof(b), "完成 %lu.%02lus", static_cast<unsigned long>(cs / 100),
                          static_cast<unsigned long>(cs % 100));
            lv_label_set_text(sch_pill_lbl_, b);
        }
    } else {
        tick_schulte();
    }
}

void ScreenGame::tick_schulte()
{
    if (sch_err_ticks_ > 0) {
        if (--sch_err_ticks_ == 0 && sch_err_idx_ >= 0 && sch_err_idx_ < 16 && sch_cells_[sch_err_idx_]) {
            if (sch_nums_[sch_err_idx_] >= sch_next_) {
                lv_obj_set_style_bg_color(sch_cells_[sch_err_idx_], col(0x221D3D), 0);
                lv_obj_set_style_border_color(sch_cells_[sch_err_idx_], col(kGameAccents[4]), 0);
            }
            sch_err_idx_ = -1;
        }
    }
    if (!sch_running_ || sch_done_ || !sch_pill_lbl_) return;
    const uint32_t cs = static_cast<uint32_t>((esp_timer_get_time() - sch_start_us_) / 10000);
    char b[48];
    std::snprintf(b, sizeof(b), "%lu.%02lus · 找 %u", static_cast<unsigned long>(cs / 100),
                  static_cast<unsigned long>(cs % 100), static_cast<unsigned>(sch_next_));
    lv_label_set_text(sch_pill_lbl_, b);
}

/* ============================================================================
 * 5. Spin Wheel (Radial Shaded + 16 Rim Pearls + Sharp Pointer) + 3D Dice + 3D Coin
 * ========================================================================== */

void ScreenGame::load_wheel_items()
{
    const auto cfg = watch_config::get();
    whl_custom_title_ = watch_config::sanitize_wheel_title(cfg.wheel_title);
    whl_items_ = split_pipe(watch_config::sanitize_wheel_options(cfg.wheel_options));
    if (whl_items_.size() > 8) whl_items_.resize(8);
    if (whl_items_.size() < 2) {
        whl_items_ = {"火锅", "烧烤", "拉面", "轻食"};
    }
}

void ScreenGame::build_wheel_view()
{
    whl_spinning_ = false;
    whl_reload_ = false;
    whl_alt_ticks_ = 0;
    whl_sparkle_ = 0;

    make_top_pill(sub_view_, "", kGameDomeTints[5], kGameAccents[5], &whl_title_lbl_);

    whl_stage_ = lv_obj_create(sub_view_);
    lv_obj_remove_style_all(whl_stage_);
    lv_obj_set_size(whl_stage_, kWheelSize, kWheelSize);
    lv_obj_set_pos(whl_stage_, (360 - kWheelSize) / 2, kStageTop);
    lv_obj_add_flag(whl_stage_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(whl_stage_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(whl_stage_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e))) self->trigger_wheel_spin();
    }, LV_EVENT_SHORT_CLICKED, this);

    // The back button's extended touch area reaches y=80. Give it priority
    // over the clickable stage even while the stage slides between modes.
    add_back_button();
    if (!make_canvas(whl_stage_, kWheelSize, 0, whl_canvas_, whl_buf_)) return;

    for (int i = 0; i < 8; ++i) {
        lv_obj_t *l = lv_label_create(whl_stage_);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(0xFFFFFF), 0);
        lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
        lv_label_set_text(l, "");
        whl_slice_lbls_[i] = l;
    }

    /* Spun-Metal Double-Ring Center Medallion */
    whl_center_btn_ = lv_obj_create(whl_stage_);
    watch_ui::style_card(whl_center_btn_, 0x161B28, LV_RADIUS_CIRCLE, 0);
    watch_ui::apply_theme_press(whl_center_btn_);
    lv_obj_set_size(whl_center_btn_, 48, 48);
    lv_obj_center(whl_center_btn_);
    lv_obj_set_style_border_width(whl_center_btn_, 3, 0);
    lv_obj_set_style_border_color(whl_center_btn_, col(0xFDE047), 0);
    lv_obj_add_flag(whl_center_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(whl_center_btn_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    lv_obj_add_event_cb(whl_center_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e))) self->trigger_wheel_spin();
    }, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_t *play_ico = lv_label_create(whl_center_btn_);
    lv_obj_set_style_text_font(play_ico, &font_icons, 0);
    lv_obj_set_style_text_color(play_ico, col(0xFDE047), 0);
    lv_label_set_text(play_ico, WI_PLAY);
    lv_obj_align(play_ico, LV_ALIGN_CENTER, 2, 0);

    whl_result_pill_ = lv_obj_create(sub_view_);
    watch_ui::style_card(whl_result_pill_, 0x31240D, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(whl_result_pill_, 140, 30);
    lv_obj_align(whl_result_pill_, LV_ALIGN_TOP_MID, 0, 302);
    lv_obj_set_style_bg_opa(whl_result_pill_, 240, 0);
    lv_obj_remove_flag(whl_result_pill_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_add_flag(whl_result_pill_, LV_OBJ_FLAG_HIDDEN);

    whl_result_lbl_ = lv_label_create(whl_result_pill_);
    lv_obj_set_style_text_font(whl_result_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(whl_result_lbl_, col(0xFEF08A), 0);
    lv_obj_set_width(whl_result_lbl_, 126);
    lv_obj_set_style_text_align(whl_result_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(whl_result_lbl_, LV_LABEL_LONG_SCROLL);
    lv_label_set_text(whl_result_lbl_, "");
    lv_obj_center(whl_result_lbl_);

    for (int i = 0; i < 4; ++i) {
        whl_dots_[i] = make_dot(sub_view_, 0, 318, 6, 6, LV_RADIUS_CIRCLE, 0x334155);
    }

    set_wheel_mode(whl_mode_, 0);

    game_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenGame *>(lv_timer_get_user_data(tm));
        if (self && self->active_view_ == View::Wheel) self->tick_wheel();
    }, 30, this);
}

void ScreenGame::set_wheel_mode(int mode, int anim_dir)
{
    if (!whl_buf_ || !whl_canvas_) return;
    piece_bounds_ = {0,0,-1,-1};
    // The canvas is shared. Clear the whole former scene once on a mode
    // change, then only the union of the moving piece and its shadow.
    std::fill_n(whl_buf_, kWheelSize * kWheelSize, canvas_background(sub_view_));
    lv_obj_invalidate(whl_canvas_);
    whl_mode_ = std::clamp(mode, 0, 3);
    whl_spinning_ = false;
    whl_alt_ticks_ = 0;
    whl_sparkle_ = 0;

    if (whl_result_pill_) lv_obj_add_flag(whl_result_pill_, LV_OBJ_FLAG_HIDDEN);

    constexpr int kDotGap = 6;
    constexpr int kActiveW = 18;
    constexpr int kIdleW = 6;
    const int total_w = 3 * kIdleW + kActiveW + 3 * kDotGap;
    int dx = (360 - total_w) / 2;
    for (int i = 0; i < 4; ++i) {
        if (!whl_dots_[i]) continue;
        const bool on = (i == whl_mode_);
        const int dw = on ? kActiveW : kIdleW;
        lv_obj_set_size(whl_dots_[i], dw, 6);
        lv_obj_set_pos(whl_dots_[i], dx, 336);
        lv_obj_set_style_bg_color(whl_dots_[i], col(on ? kGameAccents[5] : 0x334155), 0);
        dx += dw + kDotGap;
    }

    const bool is_wheel = (whl_mode_ == 0 || whl_mode_ == 1);
    if (whl_center_btn_) {
        if (is_wheel) lv_obj_remove_flag(whl_center_btn_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(whl_center_btn_, LV_OBJ_FLAG_HIDDEN);
    }
    if (whl_mode_ == 0) {
        load_wheel_items();
        whl_reload_ = false;
        lv_label_set_text(whl_title_lbl_, whl_custom_title_.c_str());
    } else if (whl_mode_ == 1) {
        whl_items_ = {"冲就完了", "再想想", "先歇会", "听天由命"};
        lv_label_set_text(whl_title_lbl_, "做不做");
    } else if (whl_mode_ == 2) {
        if (whl_title_lbl_) lv_label_set_text(whl_title_lbl_, "幸运骰子");
        draw_dice_canvas(1.0f, false);
    } else {
        if (whl_title_lbl_) lv_label_set_text(whl_title_lbl_, "抛硬币");
        draw_coin_canvas(1.0f, false);
    }

    // Text and visibility change only with the mode, never at frame rate.
    const int count = is_wheel ? int(whl_items_.size()) : 0;
    for (int i = 0; i < 8; ++i) {
        auto *label = whl_slice_lbls_[i];
        if (i < count) {
            lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(label, utf8_short(whl_items_[i], count <= 4 ? 4 : 3).c_str());
        } else lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
    }
    if (is_wheel) draw_wheel_canvas();
    else {
        lv_label_set_text(whl_result_lbl_, whl_mode_ == 2 ? "点击掷骰子" : "点击抛硬币");
        lv_obj_remove_flag(whl_result_pill_, LV_OBJ_FLAG_HIDDEN);
    }
    if (anim_dir != 0 && whl_stage_) {
        animate_dial_glide(whl_stage_, (360 - kWheelSize) / 2, kStageTop, anim_dir > 0 ? 52 : -52, 195);
    }
}

void ScreenGame::trigger_wheel_spin()
{
    if (whl_spinning_ || whl_alt_ticks_ > 0 || !whl_buf_) return;
    if (!whl_mode_ && whl_reload_) set_wheel_mode(0, 0);
    whl_sparkle_ = 0;
    lv_obj_add_flag(whl_result_pill_, LV_OBJ_FLAG_HIDDEN);
    if (whl_mode_ <= 1) {
        const int n = int(whl_items_.size());
        if (n < 2 || n > 8) return;
        // Select a sector independently of animation speed. Its midpoint
        // must finish directly under the fixed twelve o'clock pointer.
        whl_alt_final_ = esp_random() % n;
        whl_start_angle_ = whl_angle_;
        const float stop = 1.5f * kPi - (whl_alt_final_ + 0.5f) * (kTwoPi / n);
        whl_travel_ = 2 * kTwoPi + wrap_angle(stop - whl_angle_);
        whl_start_us_ = esp_timer_get_time();
        whl_spinning_ = true;
        return;
    }
    whl_alt_total_ = (whl_mode_ == 2) ? 28 : 34;
    whl_alt_ticks_ = whl_alt_total_;
    whl_alt_final_ = (whl_mode_ == 2) ? static_cast<int>(1 + (esp_random() % 6))
                                      : static_cast<int>(esp_random() % 2);
}

void ScreenGame::tick_wheel()
{
    if (whl_mode_ == 0 || whl_mode_ == 1) {
        if (!whl_spinning_) return;
        const float t = std::min(1.0f, (esp_timer_get_time() - whl_start_us_) / 2200000.0f);
        const float u = 1.0f - t;
        whl_angle_ = wrap_angle(whl_start_angle_ + whl_travel_ * (1.0f - u * u * u));
        draw_wheel_canvas();
        if (t >= 1.0f) {
            whl_spinning_ = false;
            const auto &win = whl_items_[whl_alt_final_];
            if (whl_result_lbl_) lv_label_set_text(whl_result_lbl_, win.c_str());
            if (whl_result_pill_) lv_obj_remove_flag(whl_result_pill_, LV_OBJ_FLAG_HIDDEN);
            watch_game::record_wheel(win);
        }
        return;
    }

    if (whl_alt_ticks_ > 0) {
        --whl_alt_ticks_;
        const float t = 1.0f - static_cast<float>(whl_alt_ticks_) / static_cast<float>(std::max(1, whl_alt_total_));

        if (whl_mode_ == 2) {
            if (whl_alt_ticks_ == 0) {
                whl_dice_face_ = whl_alt_final_;
                whl_sparkle_ = 10;
                draw_dice_canvas(1.0f, false);
                char b[16];
                std::snprintf(b, sizeof(b), "%d 点", whl_dice_face_);
                if (whl_result_lbl_) lv_label_set_text(whl_result_lbl_, b);
                if (whl_result_pill_) lv_obj_remove_flag(whl_result_pill_, LV_OBJ_FLAG_HIDDEN);
                watch_game::record_wheel(std::string("骰子:") + b);
            } else {
                if (whl_alt_ticks_ <= 4) {
                    whl_dice_face_ = whl_alt_final_;
                } else if ((whl_alt_ticks_ % 2) == 0) {
                    whl_dice_face_ = static_cast<int>(1 + (esp_random() % 6));
                }
                draw_dice_canvas(t, true);
            }
        } else {
            if (whl_alt_ticks_ == 0) {
                whl_coin_face_ = whl_alt_final_;
                whl_sparkle_ = 10;
                draw_coin_canvas(1.0f, false);
                const char *res = (whl_coin_face_ == 0) ? "正面" : "反面";
                if (whl_result_lbl_) lv_label_set_text(whl_result_lbl_, res);
                if (whl_result_pill_) lv_obj_remove_flag(whl_result_pill_, LV_OBJ_FLAG_HIDDEN);
                watch_game::record_wheel(std::string("硬币:") + res);
            } else {
                draw_coin_canvas(t, true);
            }
        }
        return;
    }

    if (whl_sparkle_ > 0) {
        --whl_sparkle_;
        if (whl_mode_ == 2) draw_dice_canvas(1.0f, false);
        else draw_coin_canvas(1.0f, false);
    }
}

void ScreenGame::draw_wheel_canvas()
{
    if (!whl_buf_ || !whl_canvas_) return;
    // Slice edges are shared by adjacent sectors. Intersect the two
    // oriented half-planes with each row, then paint the three flat spans.
    // This removes the polar division and angle lookup at every pixel.
    const int n = std::clamp<int>(static_cast<int>(whl_items_.size()), 2, 8);
    constexpr int w = kWheelSize, cx = w / 2, cy = w / 2, radius = 94;
    // Reset the annulus underneath the antialiased rim and moving beads.
    // Blending against the last frame here would leave an accumulating fringe.
    const auto bg = canvas_background(sub_view_);
    for (int y = -102; y <= 102; ++y) {
        const int inside = std::abs(y) < radius ? int(std::sqrt(float(radius * radius - y * y))) : 0;
        const int outside = int(std::sqrt(float(103 * 103 - y * y)));
        auto *line = whl_buf_ + (cy + y) * w + cx;
        std::fill(line - outside, line - inside + 1, bg);
        std::fill(line + inside, line + outside + 1, bg);
    }
    buf_rect(whl_buf_, w, w, cx - 10, 3, 21, 10, bg);
    const float step = kTwoPi / n;
    float dx[9], dy[9];
    for (int i = 0; i < n; ++i) {
        dx[i] = std::cos(whl_angle_ + i * step);
        dy[i] = std::sin(whl_angle_ + i * step);
    }
    dx[n] = dx[0];
    dy[n] = dy[0];
    for (int y = -radius; y <= radius; ++y) {
        const int span = int(std::sqrt(float(radius * radius - y * y)));
        const int mid = std::abs(y) < 60 ? int(std::sqrt(float(3600 - y * y))) : 0;
        auto *row = whl_buf_ + (cy + y) * w + cx;
        for (int i = 0; i < n; ++i) {
            int x0 = -span, x1 = span;
            for (int k = i; k <= i + 1; ++k) {
                const float a = k == i ? dy[k] : -dy[k];
                const float b = y * (k == i ? dx[k] : -dx[k]);
                if (std::abs(a) < 1e-6f) {
                    if (b < 0) x0 = radius + 1;
                } else if (a > 0)
                    x1 = std::min(x1, int(std::floor(b / a)));
                else
                    x0 = std::max(x0, int(std::ceil(b / a)));
            }
            if (x0 > x1) continue;
            const uint16_t base = rgb565(kWheelPalette[i]);
            const int left = std::clamp(-mid, x0, x1 + 1), right = std::clamp(mid, x0, x1 + 1);
            std::fill(row + x0, row + left, base);
            std::fill(row + left, row + right, blend565(base, rgb565(0xFFFFFF), 46));
            std::fill(row + right, row + x1 + 1, base);
            if (left > x0 && left == -mid && mid)
                coverage(row[left], base, .5f + (mid * mid + y * y - 3600) / 120.f);
            if (right <= x1 && right == mid && mid)
                coverage(row[right], blend565(base, rgb565(0xFFFFFF), 46),
                         .5f + (3600 - mid * mid - y * y) / 120.f);
        }
    }
    for (int i = 0; i < n; ++i) {
        buf_line(whl_buf_, w, w, cx, cy, cx + dx[i] * radius, cy + dy[i] * radius, rgb565(0x0F172A), 2.2f);
    }
    buf_ring(whl_buf_, w, w, cx, cy, 97, 93, rgb565(0xFEF3C7));
    buf_ring(whl_buf_, w, w, cx, cy, 102, 96, rgb565(0xE39A17));
    buf_ring(whl_buf_, w, w, cx, cy, 102, 101, rgb565(0xFDE047));
    for (int i = 0; i < 16; ++i) {
        const float a = whl_angle_ + i * (kTwoPi / 16.f);
        buf_circle(whl_buf_, w, w, cx + std::cos(a) * 99, cy + std::sin(a) * 99, 1.9f,
                   (i & 1) ? rgb565(0xFFFFFF) : rgb565(0xFEF08A));
    }
    for (int y = 0; y <= 16; ++y) {
        const float span = (16 - y) * .5625f + .5f;
        auto *row = whl_buf_ + (4 + y) * w + cx;
        for (int x = -9; x <= 9; ++x) {
            const float edge = span - std::abs(x);
            if (edge <= -.5f) continue;
            coverage(row[x], rgb565(0xFEF9C3), edge + .5f);
            if (y) coverage(row[x], rgb565(x < 0 ? 0xFDE047 : 0xD97706), edge - 1);
        }
    }
    for (int i = 0; i < n; ++i) {
        const float mid = whl_angle_ + (i + 0.5f) * step;
        lv_obj_align(whl_slice_lbls_[i], LV_ALIGN_CENTER, int(std::cos(mid) * 61.0f), int(std::sin(mid) * 61.0f));
    }
    invalidate_game_rect(whl_canvas_, cx - 103, 3, 207, cy + 103 - 2);
}

// Invalidate the swept bounds of the object and its shadow separately.
// Never rely on the new frame containing every pixel of the old frame.
void ScreenGame::clear_wheel_piece(int x, int y, int rx, int ry, bool sparks)
{
    constexpr int w = kWheelSize;
    lv_area_t next{std::max(0, x - rx), std::max(0, y - ry), std::min(w - 1, x + rx), std::min(w - 1, y + ry)};
    if (sparks) next = {w / 2 - 82, w / 2 - 78, w / 2 + 82, w / 2 + 86};
    lv_area_t dirty = next;
    if (piece_bounds_.x2 >= 0) {
        dirty.x1 = std::min(dirty.x1, piece_bounds_.x1);
        dirty.y1 = std::min(dirty.y1, piece_bounds_.y1);
        dirty.x2 = std::max(dirty.x2, piece_bounds_.x2);
        dirty.y2 = std::max(dirty.y2, piece_bounds_.y2);
    }
    piece_bounds_ = next;
    const uint16_t bg = canvas_background(sub_view_);
    const int width = dirty.x2 - dirty.x1 + 1, height = dirty.y2 - dirty.y1 + 1;
    buf_rect(whl_buf_, w, w, dirty.x1, dirty.y1, width, height, bg);
    invalidate_game_rect(whl_canvas_, dirty.x1, dirty.y1, width, height);
    buf_rect(whl_buf_, w, w, w / 2 - 76, w / 2 + 34, 153, 49, bg);
    invalidate_game_rect(whl_canvas_, w / 2 - 76, w / 2 + 34, 153, 49);
}

void ScreenGame::draw_dice_canvas(float t, bool rolling)
{
    if (!whl_buf_ || !whl_canvas_) return;
    const int cx = kWheelSize / 2;
    const int base_y = kWheelSize / 2 + 4;

    float lift = 0.0f;
    float sx = 1.44f, sy = 1.44f;
    int ox = 0;
    if (rolling) {
        if (t < 0.72f) {
            const float u = t / 0.72f;
            lift = std::sin(u * kPi) * 48.0f;
            sx = 1.44f * (0.78f + 0.32f * std::fabs(std::cos(u * kPi * 4.5f)));
            sy = 1.44f * (0.84f + 0.24f * std::fabs(std::sin(u * kPi * 4.5f)));
            ox = static_cast<int>(std::sin(u * kPi * 3.0f) * 14.0f);
        } else {
            const float u = (t - 0.72f) / 0.28f;
            lift = std::sin(u * kPi) * 14.0f;
            const float sq = (u > 0.7f) ? 0.08f * std::sin((u - 0.7f) * kPi / 0.3f) : 0.0f;
            sx = 1.44f * (1.0f + sq);
            sy = 1.44f * (1.0f - sq);
        }
    }

    clear_wheel_piece(cx + ox, base_y - int(lift), int(34 * sx) + 2, int(34 * sy) + 2,
                      !rolling && whl_sparkle_ > 0);
    buf_ellipse(whl_buf_, kWheelSize, kWheelSize, cx, base_y + 52, 70, 20, rgb565(0x1E293B), 95);
    const float sh_scale = std::max(0.42f, 1.0f - lift / 90.0f);
    buf_ellipse(whl_buf_, kWheelSize, kWheelSize, cx + ox, base_y + 54, static_cast<int>(45 * sh_scale),
                static_cast<int>(11 * sh_scale), rgb565(0x04070D), 215);

    const int cy = base_y - static_cast<int>(lift);
    game_assets::paint_die(whl_buf_, cx + ox, cy, whl_dice_face_, sx, sy);

    if (!rolling && whl_sparkle_ > 0) {
        draw_sparkles(whl_buf_, kWheelSize, kWheelSize, cx, base_y, 44, whl_sparkle_, 10, rgb565(0xFDE047),
                      rgb565(0xFB7185));
    }
}

void ScreenGame::draw_coin_canvas(float t, bool flipping)
{
    if (!whl_buf_ || !whl_canvas_) return;
    const int cx = kWheelSize / 2;
    const int base_y = kWheelSize / 2 + 4;

    float lift = 0.0f;
    float scale_y = 1.34f;
    float scale_x = 1.34f;
    int face = whl_coin_face_;
    bool edge_glint = false;

    if (flipping) {
        const float target_turns = (whl_alt_final_ == whl_coin_face_) ? 6.0f : 5.0f;
        const float eased = 1.0f - (1.0f - t) * (1.0f - t);
        const float theta = (whl_coin_face_ + eased * target_turns) * kPi;
        const float c = std::cos(theta);
        face = (c >= 0.0f) ? 0 : 1;
        const float ab = std::fabs(c);
        if (t < 0.78f) {
            const float u = t / 0.78f;
            lift = std::sin(u * kPi) * 52.0f;
            scale_y = 1.34f * (1.0f + 0.14f * std::sin(u * kPi));
        } else {
            const float u = (t - 0.78f) / 0.22f;
            lift = std::sin(u * kPi) * 12.0f;
        }
        scale_x = scale_y * std::max(0.06f, ab);
        edge_glint = (ab < 0.28f);
    }

    const float sh_scale = std::max(0.40f, 1.0f - lift / 95.0f);
    clear_wheel_piece(cx, base_y - int(lift), int(40 * scale_x) + 10, int(40 * scale_y) + 3,
                      !flipping && whl_sparkle_ > 0);
    const uint32_t halo = (face == 0) ? 0x3D2B0B : 0x1E2A3D;
    buf_ellipse(whl_buf_, kWheelSize, kWheelSize, cx, base_y + 56, 74, 20, rgb565(halo), 95);
    buf_ellipse(whl_buf_, kWheelSize, kWheelSize, cx, base_y + 58, static_cast<int>(48 * sh_scale),
                static_cast<int>(10 * sh_scale), rgb565(0x03050A), 215);

    const int cy = base_y - static_cast<int>(lift);
    if (flipping && edge_glint) {
        const int rim_h = static_cast<int>(40.0f * scale_y);
        buf_ellipse(whl_buf_, kWheelSize, kWheelSize, cx + 3, cy, 7, rim_h, rgb565(0xD97706), 255);
        buf_ellipse(whl_buf_, kWheelSize, kWheelSize, cx - 2, cy, 6, rim_h, rgb565(0xFDE047), 255);
    }

    game_assets::paint_coin(whl_buf_, cx, cy, face != 0, scale_x, scale_y);
    if (!flipping && whl_sparkle_ > 0) {
        draw_sparkles(whl_buf_, kWheelSize, kWheelSize, cx, base_y, 50, whl_sparkle_, 10,
                      (face == 0) ? rgb565(0xFDE047) : rgb565(0xE2E8F0), rgb565(0xFFFFFF));
    }
}
