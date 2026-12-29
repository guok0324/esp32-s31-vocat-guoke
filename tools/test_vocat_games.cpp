// Host LVGL framebuffer tests. The game and scoring implementations are compiled from source.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include "game_assets.hpp"
extern "C" { extern const lv_font_t font_ui_14, font_ui_20, font_icons; }
#ifdef _WIN32
#define localtime_r(clock,out) localtime_s(out,clock)
#endif
#define BROOKESIA_DESCRIBE_TO_STR(x) #x
#define BROOKESIA_CHECK_FALSE_RETURN(expr,ret,...) if (!(expr)) return ret
#define ESP_LOGW(...)
#define MALLOC_CAP_8BIT 1
#define MALLOC_CAP_SPIRAM 2
static bool oom = false;
static void *heap_caps_malloc(size_t bytes, int) { return oom ? nullptr : std::malloc(bytes); }
static void heap_caps_free(void *p) { std::free(p); }
static int64_t us = 1000000;
static int64_t esp_timer_get_time() { return us; }
static uint32_t esp_random() {
    static uint32_t seed = 92175;
    return seed = 1664525 * seed + 1013904223;
}
struct Display {
    enum class RevealTarget { InPlace };
    enum class DrawSource { Lvgl };
    static Display &get_instance() { static Display display; return display; }
    bool is_click_allowed() { return true; }
    void notify_scroll_activity() {}
    void trigger_ui_action(const char *) {}
    std::function<void()> writer;
    bool reject_save = false;
    bool post_backend_task(std::function<void()> f) { if (reject_save) return false; assert(!writer); writer = f; return true; }
    void drain() { if (writer) { auto f = std::move(writer); writer = {}; f(); } }
    void reveal_from(lv_obj_t *, std::function<void()> f, int, RevealTarget) { f(); }
    bool set_active_source_role(DrawSource, std::function<void()> f) { f(); return true; }
};
namespace watch_cloud {
struct CloudClient {
    static CloudClient &get_instance() { static CloudClient c; return c; }
    void push_telemetry_now() {}
};
}
namespace watch_config {
    struct Config { std::string wheel_title = "午餐", wheel_options = "火锅|烧烤|拉面|轻食"; };
    static Config config;
    Config get() { return config; }
    std::string sanitize_wheel_options(std::string s) { return s; }
    std::string sanitize_wheel_title(std::string s) { return s; }
    bool run_on_internal_stack(std::function<bool()> f) { return f(); }
}
using nvs_handle_t = int;
using esp_err_t = int;
constexpr int ESP_OK = 0, NVS_READONLY = 0, NVS_READWRITE = 1;
constexpr int ESP_ERR_NVS_NOT_FOUND = -1;
static bool fail_read = false, fail_commit = false;
static int reads = 0, commits = 0;
static std::vector<uint8_t> nvs_blob, staged_blob;
int nvs_open(const char *, int mode, int *) {
    if (mode == NVS_READONLY) ++reads;
    return mode == NVS_READONLY && nvs_blob.empty() ? ESP_ERR_NVS_NOT_FOUND : ESP_OK;
}
int nvs_get_u8(int, const char *, uint8_t *) { return ESP_ERR_NVS_NOT_FOUND; }
int nvs_get_blob(int, const char *, void *p, size_t *size) {
    if (fail_read || *size != nvs_blob.size()) return -2;
    std::memcpy(p, nvs_blob.data(), *size);
    return ESP_OK;
}
int nvs_set_blob(int, const char *, const void *p, size_t size) {
    auto *data = static_cast<const uint8_t *>(p);
    staged_blob.assign(data, data + size);
    return ESP_OK;
}
int nvs_set_u8(int, const char *, uint8_t) { return 0; }
void nvs_close(int) {}
int nvs_commit(int) {
    ++commits;
    if (fail_commit) return -2;
    nvs_blob = staged_blob;
    return ESP_OK;
}
#include "stats.inc"
namespace round_ui { constexpr int kScreenSize = 360; }
namespace watch_ui {
    constexpr uint32_t C_GREEN = 0x22C55E, C_CORAL = 0xFF6B6B, C_SURFACE = 0x181C21;
    struct Theme {
        unsigned bg = 0, surface = C_SURFACE, surface_hi = 0x212831, text = 0xf7faff, text_sub = 0x8c9ba5;
    };
    static Theme current_theme;
    static std::function<void()> theme_listener;
    Theme theme() { return current_theme; }
    lv_color_t lv_col(uint32_t c) { return lv_color_hex(c); }
    void apply_theme_press(lv_obj_t *) {}
    void apply_screen_bg(lv_obj_t *o) {
        lv_obj_set_style_bg_color(o, lv_col(theme().bg), 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    }
    int add_theme_listener(std::function<void()> cb) { theme_listener = cb; return 1; }
    void remove_theme_listener(int) { theme_listener = {}; }
    void change_background(unsigned color) {
        current_theme.bg = color;
        theme_listener();
        lv_obj_invalidate(lv_screen_active());
    }
#include "widgets.inc"
}
#include "games.inc"
#include "../ui/charge_label.hpp"
#if defined(_MSC_VER) && !defined(__clang__)
#define __builtin_bswap16 _byteswap_ushort
#endif
using gfx_disp_t = int;
using gfx_timer_handle_t = int *;
using gfx_handle_t = int *;
struct gfx_obj_t {};
struct FakeNative { gfx_disp_t *gfx_disp; gfx_handle_t gfx_handle; };
using emote_handle_t = FakeNative *;
static int *gfx_timer_create(int *t, void (*)(void *), int, void *) { return t; }
static void gfx_timer_pause(int *) {}
static void gfx_timer_resume(int *) {}
#include "status_island.hpp"
extern "C" void brookesia_gfx_refresh_island(gfx_disp_t *) {}

static void render_charge()
{
    using namespace esp_brookesia::expression;
    static uint16_t source[360*44], result[360*44];
    int handle = 0;
    FakeNative native{&handle, &handle};
    StatusIsland ui;
    ui.strip = result;
    ui.capacity = 360*44;
    for (int i = 0; i <= 100; ++i) {
        auto label = watch_ui::make_charge_label(font_ui_20, i, i == 100);
        assert(label);
        assert(ui.power_hint(&native, std::move(label)));
        us += 320000;
        ui.tick();
        assert(ui.compose(0, 42, 360, 86, source, false) == result);
        assert(result[22*360+262] != 0);
        if (i != 100 && i != 87) continue;
        auto *f = fopen((i == 100 ? "full.rgb565" : "charging.rgb565"), "wb");
        assert(f);
        fwrite(result, 1, sizeof(result), f);
        fclose(f);
    }
    for (int i : {87, 100}) {
        ui.end_charge();
        us += 320000;
        ui.tick();
        assert(ui.power_hint(&native, watch_ui::make_charge_label(font_ui_20, i, i == 100)));
        auto *frames = fopen(i == 100 ? "full.seq" : "charging.seq", "wb");
        assert(frames);
        for (int step = 0; step < 58; ++step) {
            us = ui.started + step * 1000000LL / 24;
            ui.tick();
            assert(ui.compose(0, 42, 360, 86, source, false) == result);
            for (unsigned y = 0; y < 44; ++y)
                fwrite(&result[y*360 + 68], 2, 224, frames);
        }
        fclose(frames);
    }
    puts("OK LVGL charge glyphs and GFX composition, 0 through 100 percent");
}
static size_t flushed_pixels = 0;
static uint16_t frame[360*360], buf[360*360];
void flush(lv_display_t *d, const lv_area_t *a, uint8_t *p) {
    assert(a->x1 >= 0 && a->x2 < 360 && a->y1 >= 0 && a->y2 < 360);
    flushed_pixels += (a->x2 - a->x1 + 1) * (a->y2 - a->y1 + 1);
    for (int y = a->y1; y <= a->y2; ++y) {
        auto bytes = 2*(a->x2 - a->x1 + 1);
        memcpy(&frame[y*360 + a->x1], p, bytes);
        p += bytes;
    }
    lv_display_flush_ready(d);
}
void capture(const char *name) {
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(nullptr);
    auto *f = fopen((std::string(name) + ".rgb565").c_str(), "wb");
    assert(f);
    fwrite(frame, 1, sizeof(frame), f);
    fclose(f);
}
// Report LVGL output area separately from host CPU time. Neither measures panel fps.
template <class Draw> static void measure(const char *scene, Draw draw)
{
    using clock = std::chrono::steady_clock;
    constexpr int frames = 100;
    lv_refr_now(nullptr);
    flushed_pixels = 0;
    auto start = clock::now();
    for (int i = 0; i < frames; ++i) {
        draw(i);
        lv_refr_now(nullptr);
    }
    double elapsed = std::chrono::duration<double, std::micro>(clock::now() - start).count();
    printf("BENCH %s %.1f pixels/frame, %.1f us/frame on host\n", scene, double(flushed_pixels) / frames,
           elapsed / frames);
}

// Alternate partial and complete paints and compare raw pixels. A stale pixel
// in a blend fringe is visible even if none of the gameplay assertions fail.
static void verify_frames(ScreenGame &g)
{
    using Entry = ScreenGame::GameEntry;
    static uint16_t partial[360 * 360];
    int pairs = 0;
    uint16_t expected_bg = 0;
    auto check = [&](auto paint) {
        paint();
        lv_refr_now(nullptr);
        std::copy_n(frame, 360 * 360, partial);
        uint16_t *canvas = g.whl_buf_ ? g.whl_buf_ : g.pin_buf_ ? g.pin_buf_ : g.snake_buf_;
        assert(canvas);
        std::fill_n(canvas, g.canvas_dsc_.data_size / 2, expected_bg);
        if (g.snake_buf_) g.piece_bounds_ = {0, 0, 223, 223};
        paint();
        lv_obj_invalidate(lv_screen_active());
        lv_refr_now(nullptr);
        for (int i = 0; i < 360 * 360; ++i) {
            if (partial[i] != frame[i]) {
                fprintf(stderr, "Stale pixel %d,%d: %x vs %x view %d mode %d\n", i % 360, i / 360, partial[i],
                        frame[i], int(g.active_view_), g.whl_mode_);
                abort();
            }
        }
        ++pairs;
    };
    auto check_header = [&](int x) {
        lv_obj_update_layout(g.root_);
        lv_point_t pt{x, 57};
        auto *button = lv_indev_search_obj(g.root_, &pt);
        assert(button && lv_obj_get_width(button) == 36);
        for (pt.y = 78; pt.y <= 80; ++pt.y)
            assert(lv_indev_search_obj(g.root_, &pt) == button);
    };
    g.open_game_direct(Entry::Pin);
    g.start_pin_level(8);
    for (int i = 0; i < 18; ++i) {
        g.pin_angle_ = i * .1309f;
        g.pin_shake_ = i % 4;
        g.pin_flying_ = i % 3 == 1;
        g.pin_fly_y_ = kLaunchY - 28;
        check([&] { g.render_pin(); });
    }
    for (int state : {2, 1}) {
        g.start_pin_level(8);
        g.pin_state_ = state;
        for (int flash = state == 2 ? 14 : 16; flash >= 0; --flash) {
            g.pin_flash_ = flash;
            g.pin_shake_ = std::max(0, flash - 7);
            check([&] { g.render_pin(); });
        }
    }
    g.open_game_direct(Entry::Dice);
    check_header(86);
    lv_point_t stage_point{86, 81};
    assert(lv_indev_search_obj(g.root_, &stage_point) == g.whl_stage_);
    lv_area_t bounds;
    lv_obj_get_coords(g.whl_stage_, &bounds);
    assert(bounds.y1 >= 78);
    assert(frame[0] == 0);
    for (int face = 1; face <= 6; ++face) {
        g.whl_dice_face_ = face;
        check([&] { g.draw_dice_canvas(1, false); });
        int count = 0;
        for (int v = -1; v <= 1; ++v)
            for (int u = -1; u <= 1; ++u) {
                auto pixel = g.whl_buf_[(kWheelSize / 2 + 2 + v * 22) * kWheelSize + kWheelSize / 2 + u * 22];
                if (((pixel >> 5) & 63) < 43) ++count;
            }
        assert(count == face);
        capture(("face" + std::to_string(face)).c_str());
    }
    for (int mode : {2, 3}) {
        g.set_wheel_mode(mode);
        for (int i = 0; i <= 60; ++i) {
            check([&] {
                if (mode == 2)
                    g.draw_dice_canvas(i / 60.f, true);
                else
                    g.draw_coin_canvas(i / 60.f, true);
            });
            if (i == 26 || i == 10 || i == 49)
                capture(((mode == 2 ? "roll" : "flip") + std::to_string(i)).c_str());
            assert(frame[73 * 360 + 86] != 0); // bottom of the back button
        }
        for (int i = 10; i >= 0; --i) {
            g.whl_sparkle_ = i;
            check([&] {
                if (mode == 2)
                    g.draw_dice_canvas(1, false);
                else
                    g.draw_coin_canvas(1, false);
            });
        }
    }
    for (int n = 2; n <= 8; ++n) {
        watch_config::config.wheel_options = "1";
        for (int i = 2; i <= n; ++i) watch_config::config.wheel_options += "|" + std::to_string(i);
        g.set_wheel_mode(0);
        for (int i = 0; i < 15; ++i) {
            g.whl_angle_ = i * kTwoPi / 15;
            check([&] { g.draw_wheel_canvas(); });
            for (int k = 0; k < n; ++k) {
                const float a = g.whl_angle_ + (k + .5f) * kTwoPi / n;
                int x = kWheelSize / 2 + int(std::cos(a) * 77), y = kWheelSize / 2 + int(std::sin(a) * 77);
                assert(g.whl_buf_[y * kWheelSize + x] == rgb565(kWheelPalette[k]));
            }
        }
    }
    g.open_game_direct(Entry::Snake);
    check_header(86);
    check_header(274);
    lv_obj_add_flag(g.snake_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < 24; ++i) {
        g.snake_body_ = {{i % 12 + 2, i % 14}, {i % 12 + 1, i % 14}, {i % 12, i % 14}};
        g.snake_dir_ = i % 4;
        g.snake_fx_ticks_ = i % 9;
        g.snake_fx_x_ = (i * 5) % 14;
        g.snake_fx_y_ = (i * 3) % 14;
        g.snake_bonus_x_ = i % 2 ? 0 : -1;
        g.snake_bonus_y_ = 0;
        g.snake_food_x_ = i % 14;
        check([&] { g.render_snake(); });
    }
    // An active game keeps its original background through a remote theme
    // change. The next game picks up the new color, including mode changes.
    g.open_game_direct(Entry::Pin);
    watch_ui::change_background(0x080808);
    check([&] { g.render_pin(); });
    assert(g.pin_buf_[(kPinCY - 90) * kPinSize + kPinSize / 2 - 90] == expected_bg);
    g.open_game_direct(Entry::Dice);
    expected_bg = rgb565(0x080808);
    assert(g.whl_buf_[0] == expected_bg);
    watch_ui::change_background(0);
    check([&] { g.draw_dice_canvas(.35f, true); });
    const int shadow_corner = (kWheelSize / 2 + 34) * kWheelSize + kWheelSize / 2 - 76;
    assert(g.whl_buf_[shadow_corner] == expected_bg);
    g.set_wheel_mode(3);
    check([&] { g.draw_coin_canvas(.4f, true); });
    assert(g.whl_buf_[shadow_corner] == expected_bg);
    g.set_wheel_mode(0);
    check([&] { g.draw_wheel_canvas(); });
    assert(g.whl_buf_[3 * kWheelSize + kWheelSize / 2] == expected_bg);
    printf("OK %d incremental vs clean framebuffer pairs, theme changes, header hit tests, "
           "six pip counts and sector colors\n", pairs);
}

static void measure_games()
{
    using Entry = ScreenGame::GameEntry;
    auto *original = lv_screen_active();
    ScreenGame game;
    assert(game.on_enter("", ""));
    game.open_game_direct(Entry::Pin);
    game.start_pin_level(8);
    for (int i = 0; i < 5; ++i) game.pin_stuck_.push_back((i + .5f) * kTwoPi / 5);
    measure("pin", [&](int i) {
        game.pin_angle_ = i * .049f;
        game.render_pin();
    });
    capture("pin8");
    game.open_game_direct(Entry::Dice);
    game.whl_dice_face_ = 6;
    capture("dice6");
    measure("dice", [&](int i) { game.draw_dice_canvas(i / 100.f, true); });
    game.open_game_direct(Entry::Coin);
    game.whl_coin_face_ = 0;
    capture("heads");
    measure("coin", [&](int i) { game.draw_coin_canvas(i / 100.f, true); });
    game.open_game_direct(Entry::Wheel);
    measure("wheel", [&](int i) {
        game.whl_angle_ = i * .057f;
        game.draw_wheel_canvas();
    });
    game.open_game_direct(Entry::Snake);
    game.snake_body_ = {{8, 8}, {7, 8}, {6, 8}, {6, 7}, {6, 6}, {5, 6}, {4, 6}, {3, 6}};
    game.snake_food_x_ = 10;
    game.snake_food_y_ = 8;
    game.snake_bonus_x_ = 4;
    game.snake_bonus_y_ = 4;
    lv_obj_add_flag(game.snake_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    game.render_snake();
    capture("serpent");
    measure("snake", [&](int i) {
        game.snake_pulse_ = i * 4;
        for (auto &p : game.snake_body_) p.first += i % 2 ? -1 : 1;
        game.render_snake();
    });
    verify_frames(game);
    assert(game.on_exit("", ""));
    lv_screen_load(original);
    Display::get_instance().drain();
}
static lv_obj_t *find_label(lv_obj_t *node, const char *text)
{
    if (lv_obj_check_type(node, &lv_label_class) && std::strstr(lv_label_get_text(node), text)) return node;
    for (uint32_t i = 0; i < lv_obj_get_child_count(node); ++i) {
        if (auto *found = find_label(lv_obj_get_child(node, i), text)) return found;
    }
    return nullptr;
}

static void verify_leaderboard(ScreenGame &g)
{
    using namespace watch_game;
    // Upload keeps the highest score, but the lowest time separately for each grid.
    record_2048(99999, 512);
    record_2048(1000, 128);
    record_schulte(3, 326);
    record_schulte(3, 451);
    record_schulte(4, 610);
    record_schulte(4, 740);
    auto *stats = to_json();
    auto *schulte = cJSON_GetObjectItemCaseSensitive(stats, "schulte");
    auto *tiles = cJSON_GetObjectItemCaseSensitive(stats, "g2048");
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(tiles, "best")) == 99999);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(schulte, "best")) == 326);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(schulte, "aux")) == 610);
    cJSON_Delete(stats);

    auto receive = [](const char *json) {
        auto *msg = cJSON_Parse(json);
        assert(msg);
        set_global_best_from_json(msg);
        cJSON_Delete(msg);
        lv_tick_inc(600);
        lv_timer_handler();
    };
    g.open_game_direct(ScreenGame::GameEntry::Records);
    receive(R"({"players":2,"g2048":{"v":512}})");
    assert(!global_best().valid); // Not bound yet.
    set_global_best_binding(true, 12, "owner-a");
    auto *pending = find_label(g.sub_view_, "3x3 全网最佳 · 暂未同步");
    assert(pending && find_label(g.sub_view_, "4x4 全网最佳 · 暂未同步"));
    auto *list = lv_obj_get_parent(lv_obj_get_parent(pending));
    lv_obj_update_layout(list);
    lv_obj_scroll_to_y(list, 220, LV_ANIM_OFF);
    const int y = lv_obj_get_scroll_y(list);
    assert(y > 0);
    receive(R"({"players":7,"g2048":{"v":99999,"me":true},"pin":{"v":12},"snake":{"v":88},
                 "reflex":{"v":180},"schulte3":{"v":117,"h":"蓝猫"},"schulte4":{"v":259,"h":"星星"}})");
    const auto best = global_best();
    assert(best.valid && best.players == 7 && best.g2048.is_self && best.g2048.value == 99999);
    assert(best.pin.value == 12 && best.snake.value == 88 && best.reflex.value == 180);
    assert(best.schulte3.value == 117 && best.schulte4.value == 259);
    assert(lv_obj_is_valid(list) && lv_obj_get_scroll_y(list) == y);
    assert(find_label(g.sub_view_, "全网第一 99999 分") && find_label(g.sub_view_, "全网 180 ms"));
    auto *record = find_label(g.sub_view_, "3x3 全网 1.17s");
    assert(record && find_label(g.sub_view_, "4x4 全网 2.59s"));
    capture("records-live");
    lv_obj_send_event(lv_obj_get_parent(record), LV_EVENT_SHORT_CLICKED, nullptr);
    assert(find_label(g.sub_view_, "保持者 蓝猫") && find_label(g.sub_view_, "保持者 星星"));
    receive(R"({"players":8,"schulte3":{"v":101,"me":true},"schulte4":{"v":225,"h":"小虎"}})");
    assert(find_label(g.sub_view_, "3x3 全网最快 1.01s") && find_label(g.sub_view_, "4x4 全网最快 2.25s"));
    assert(find_label(g.sub_view_, "本机全网第一") && find_label(g.sub_view_, "保持者 小虎"));
    assert(!find_label(g.sub_view_, "保持者 星星"));
    capture("records-schulte");

    const auto rev = global_best().revision;
    set_global_best_binding(true, 12, "owner-a"); // Same-account reconnect retains the board.
    for (const char *bad : {
            R"({})", R"({"type":"game_global_best"})", R"({"ok":false,"players":0})",
            R"({"error":"failed","players":0})", R"({"players":"2"})", R"({"players":-1})",
            R"({"players":3.5})", R"({"players":4294967296})", R"({"players":1,"snake":[]})",
            R"({"players":1,"g2048":{"v":55},"schulte4":{"v":-1}})",
            R"({"players":1,"reflex":{"v":0.5}})", R"({"players":1,"pin":{"v":"1"}})",
            R"({"players":1,"pin":{"v":4294967296}})", R"({"players":0,"pin":{"v":3}})",
            R"({"players":1,"pin":{"v":1,"h":4}})", R"({"players":1,"pin":{"v":1,"me":"no"}})",
            R"({"players":0,"binding_generation":11})", R"({"players":0,"binding_generation":12.1})",
            R"({"players":0,"owner":"owner-b"})"}) {
        receive(bad);
        assert(global_best().revision == rev);
    }
    assert(find_label(g.sub_view_, "本机全网第一") && find_label(g.sub_view_, "保持者 小虎"));

    // Pending unbind hides both scores and holders on an already open detail page.
    set_global_best_binding(false);
    receive(R"({"players":1,"schulte4":{"v":250,"h":"小虎"}})");
    assert(!global_best().valid && global_best().revision != rev);
    assert(!find_label(g.sub_view_, "本机全网第一") && !find_label(g.sub_view_, "保持者 小虎"));
    assert(find_label(g.sub_view_, "3x3 全网最佳 · 暂未同步") && find_label(g.sub_view_, "4x4 全网最佳 · 暂未同步"));
    const auto local = snapshot().games[static_cast<size_t>(GameId::Schulte)];
    assert(local.best == 326 && local.aux == 610);
    set_global_best_binding(true, 13, "owner-b");
    receive(R"({"players":1,"binding_generation":12,"schulte4":{"v":250}})");
    assert(!global_best().valid);
    receive(R"({"players":0,"binding_generation":13,"owner":"owner-b","schulte3":null,"schulte4":{"v":0}})");
    assert(global_best().valid && global_best().players == 0);
    assert(find_label(g.sub_view_, "3x3 全网最佳 · 虚位以待") && find_label(g.sub_view_, "4x4 全网最佳 · 虚位以待"));
    set_global_best_binding(true, 14, "owner-b");
    assert(!global_best().valid);
    receive(R"({"players":1,"schulte4":{"v":200,"h":"小虎"}})");
    set_global_best_binding(true, 14, "owner-c");
    assert(!global_best().valid);
    set_global_best_binding(true, -1, "legacy");
    receive(R"({"players":1,"schulte4":{"v":250,"h":"小虎"}})");
    clear_game(GameId::Schulte);
    assert(global_best().valid && global_best().schulte4.value == 250);
    puts("OK leaderboard binding, generation, pending unbind, malformed snapshots, valid empty and legacy boards");
    assert(find_label(g.sub_view_, "3x3 全网最佳 · 虚位以待"));
    assert(find_label(g.sub_view_, "4x4 全网最快 2.50s"));
    assert(g.handle_back());
    auto *empty = find_label(g.sub_view_, "3x3 全网最佳 · 虚位以待");
    assert(empty && lv_obj_get_scroll_y(lv_obj_get_parent(lv_obj_get_parent(empty))) == y);
    puts("OK cJSON, score/time ranking, pending and live leaderboard, separate Schulte grids, scroll restore");
}

static void test_nvs_recovery() {
    using namespace watch_game;
    auto &display = Display::get_instance();
    const auto before = us;
    record_2048(120, 8);
    display.drain();
    assert(commits == 1 && !nvs_blob.empty());
    const auto original = nvs_blob;
    s_loaded = false; s_stats = {}; fail_read = true;
    clear_game(GameId::G2048);
    record_2048(20, 8);
    for (int i = 0; i < 40; ++i) (void)snapshot();
    assert(reads == 2 && !display.writer && !s_loaded && nvs_blob == original && to_json() == nullptr);
    fail_read = false; us += kNvsBackoffUs;
    assert(snapshot().games[0].best == 120);
    display.reject_save = true;
    record_2048(130, 8);
    assert(!display.writer && s_dirty && !s_saving);
    display.reject_save = false;
    (void)snapshot(); assert(!display.writer);
    us += kNvsBackoffUs; (void)snapshot(); assert(display.writer);
    fail_commit = true; display.drain();
    assert(commits == 2 && nvs_blob == original && s_dirty && !s_saving);
    record_2048(170, 16);
    assert(!display.writer);
    fail_commit = false; us += kNvsBackoffUs; (void)snapshot(); display.drain();
    assert(commits == 3 && !s_dirty && !s_saving);
    s_loaded = false; s_stats = {};
    assert(snapshot().games[0].plays == 3 && snapshot().games[0].best == 170);
    nvs_blob.clear(); staged_blob.clear(); s_stats = {}; s_loaded = false; us = before;
    puts("OK NVS read failure, delayed queue/commit retry, newest score and reload");
}

int main() {
    test_nvs_recovery();
    lv_init();
    auto *d = lv_display_create(360,360);
    lv_display_set_buffers(d,buf,nullptr,sizeof(buf),LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(d,flush);
    auto *original = lv_screen_active();
    render_charge();
    using Game = ScreenGame;
    using Entry = Game::GameEntry;
    {
        Game g;
        assert(g.on_enter("", ""));
        capture("hub");
        for (int i=0; i<6; ++i) {
            g.hub_idx_ = i;
            g.render_hub_card(0);
            capture(("hub"+std::to_string(i)).c_str());
        }
        g.hub_idx_ = 0;
        g.render_hub_card(0);
        for (int i = 0; i < 5; ++i) assert(g.handle_h_swipe(1));
        for (int i = 0; i < 5; ++i) assert(g.handle_h_swipe(-1));
        lv_obj_send_event(g.hub_peek_r_, LV_EVENT_SHORT_CLICKED, nullptr);
        assert(g.hub_idx_ == 1);
        lv_obj_send_event(g.hub_peek_l_, LV_EVENT_SHORT_CLICKED, nullptr);
        assert(g.hub_idx_ == 0);
        lv_obj_send_event(g.hub_card_, LV_EVENT_SHORT_CLICKED, nullptr);
        assert(g.active_view_ == Game::View::G2048 && g.handle_back());
        assert(g.active_view_ == Game::View::Hub);
        g.open_game_direct(Entry::G2048);
        std::memset(g.g2048_board_, 0, sizeof(g.g2048_board_));
        for (auto &x : g.g2048_board_[0]) x = 2;
        assert(g.slide_2048(0) && g.g2048_score_ == 8 && g.g2048_board_[0][1] == 4);
        assert(g.slide_2048(1) && g.g2048_board_[0][3] == 8);
        assert(g.slide_2048(3) && g.g2048_board_[3][3] == 8);
        assert(g.slide_2048(2) && g.g2048_board_[0][3] == 8);
        g.spawn_2048_tile();
        for (int i = 0; i < 60; ++i) g.move_dir(i%4);
        capture("tiles");
        g.reset_2048();
        assert(watch_game::snapshot().games[0].plays == 1);
        g.open_game_direct(Entry::Pin);
        assert(watch_game::snapshot().games[0].plays == 1);
        // The same time budget with different rendering cadences should give
        // the same angle, including the deliberately modulated levels.
        for (int lv = 1; lv <= 12; ++lv) {
            g.start_pin_level(lv);
            for (int frame = 0; frame < 100; ++frame) {
                us += 30000;
                g.advance_pin(us);
            }
            const float expected = g.pin_angle_;
            if (lv <= 6) assert(angle_diff(expected, 100 * g.pin_speed_) < .0001f);
            g.start_pin_level(lv);
            for (int frame = 0; frame < 25; ++frame) {
                for (int dt : {13000, 41000, 66000}) {
                    us += dt;
                    g.advance_pin(us);
                }
            }
            assert(angle_diff(expected, g.pin_angle_) < .001f);
        }
        g.start_pin_level(1);
        us += 17000;
        g.fire_pin();
        us += 28000;
        g.tick_pin();
        g.fire_pin();  // Second tap cannot replace an in-flight pin.
        const float frozen = g.pin_angle_;
        g.open_pin_picker();
        us += 5000000;
        g.tick_pin();
        g.close_pin_picker();
        assert(g.pin_angle_ == frozen);
        us += 31999;
        g.tick_pin();
        assert(g.pin_flying_ && g.pin_remaining_ == 6);
        us += 1;
        g.tick_pin();
        assert(!g.pin_flying_ && g.pin_remaining_ == 5);
        const float hit = g.pin_stuck_.back();
        g.start_pin_level(1);
        us += 17000;
        g.fire_pin();
        us += 95000;
        g.tick_pin();
        assert(g.pin_remaining_ == 5 && angle_diff(hit, g.pin_stuck_.back()) < .00001f);
        assert(angle_diff(g.pin_angle_, g.pin_speed_ * (112.f/30)) < .00001f);
        // A late frame must test the angle at impact, not at the end of the frame.
        g.start_pin_level(1);
        g.pin_stuck_ = {kPi/2 - 2*g.pin_speed_ + .15f};
        g.fire_pin();
        us += 95000;
        g.tick_pin();
        assert(g.pin_state_ == 2 && g.pin_remaining_ == 6);
        g.fire_pin();
        assert(g.pin_state_ == 0 && !g.pin_flying_ && g.pin_level_ == 1);
        for (int lv = 1; lv <= 12; ++lv) {
            g.start_pin_level(lv);
            // Wait for actual insertion windows instead of changing collision rules.
            for (int attempt = 0; attempt < 20000 && g.pin_state_ == 0; ++attempt) {
                float a = g.pin_angle_;
                for (int k = 0; k < 2; ++k)
                    a = wrap_angle(a + g.pin_speed_ * (lv < 7 ? 1 : 1 + .26f*std::sin(a*2)));
                const float target = wrap_angle(kPi/2 - a);
                bool clear = true;
                for (auto prev : g.pin_stuck_) clear &= angle_diff(target, prev) >= .165f;
                if (clear) { g.fire_pin(); us += 30000; g.tick_pin(); }
                us += 30000; g.tick_pin();
                if (lv == 4 && g.pin_remaining_ == 4 && !g.pin_flying_) capture("pins");
            }
            assert(g.pin_state_ == 1);
            for (int i = 0; i < 22; ++i) { us += 30000; g.tick_pin(); }
        }
        assert(watch_game::snapshot().games[1].plays == 13);
        assert(watch_game::snapshot().games[1].aux == 12);
        std::puts("OK pin cadence, impact timing, pause, retry, 12 levels");
        g.open_pin_picker();
        capture("picker");
        g.close_pin_picker();
        g.open_game_direct(Entry::Snake);
        g.move_dir(1);
        g.move_dir(2);
        g.move_dir(0);
        us += 400000; g.tick_snake();
        assert(g.snake_dir_ == 2);
        us += 400000; g.tick_snake();
        assert(g.snake_dir_ == 0);
        capture("snake");
        g.snake_body_.clear();
        for (int i = 1; i < 196; ++i) g.snake_body_.push_back({i%14,i/14});
        g.snake_bonus_x_ = g.snake_bonus_y_ = 0;
        assert(g.place_snake_item(false) && !g.snake_food_x_ && !g.snake_food_y_);
        assert(g.snake_bonus_x_ == -1 && !g.place_snake_item(true));
        us += 400000; g.tick_snake();
        assert(g.snake_over_ && g.snake_body_.size() == 196);
        g.tick_snake();
        assert(watch_game::snapshot().games[2].plays == 1);
        puts("OK 2048, pin 12 levels, snake full board and queued turns");
        g.open_game_direct(Entry::Reflex);
        g.start_reflex_round();
        us = g.rfx_next_us_; g.tick_reflex();
        us += 10000000; g.tick_reflex();
        assert(g.rfx_state_ == 1 && !g.rfx_hits_ && g.rfx_lit_ == -1);
        for (int i = 0; i < 10; ++i) {
            g.tap_reflex_pad(0);
            assert(g.rfx_hits_ == i);
            us = g.rfx_next_us_; g.tick_reflex();
            if (i == 3) capture("reflex");
            us += 225000;
            g.tap_reflex_pad((g.rfx_lit_+1)%8);
            assert(g.rfx_hits_ == i);
            g.tap_reflex_pad(g.rfx_lit_);
            assert(std::string(lv_label_get_text(g.rfx_center_lbl_)) == "225ms");
        }
        assert(g.rfx_state_ == 3 && watch_game::snapshot().games[3].best == 225);
        g.open_game_direct(Entry::Schulte);
        for (int n : {3,4}) {
            // Exercise the actual mode button: bypassing it rendered a 4x4 grid
            // with the old "switch to 4x4" caption in the host capture.
            assert(g.sch_mode_lbl_);
            if (g.sch_n_ != n) {
                auto *button = lv_obj_get_parent(g.sch_mode_lbl_);
                const auto event_result = lv_obj_send_event(button, LV_EVENT_SHORT_CLICKED, nullptr);
                assert(event_result == LV_RESULT_OK);
            }
            assert(g.sch_n_ == n);
            assert(std::string(lv_label_get_text(g.sch_mode_lbl_)) == (n == 3 ? "切到 4x4" : "切到 3x3"));
            const int count = n*n;
            auto index = [&](int x) { return int(std::find(g.sch_nums_, g.sch_nums_+count, x)-g.sch_nums_); };
            g.tap_schulte_cell(index(2));
            assert(!g.sch_running_);
            for (int i = 1; i <= count; ++i) {
                us += 500000;
                g.tap_schulte_cell(index(i));
                if (i == 3 && n == 4) capture("grid");
            }
            assert(g.sch_done_);
        }
        assert(watch_game::snapshot().games[4].aux == 750);
        puts("OK reflex 10 rounds with early and wrong taps, both Schulte grids");
        g.open_game_direct(Entry::Wheel);
        for (int n = 2; n <= 8; ++n) {
            watch_config::config.wheel_options = "1";
            for (int i = 2; i <= n; ++i) watch_config::config.wheel_options += "|" + std::to_string(i);
            g.reload_wheel_config();
            g.trigger_wheel_spin();
            watch_config::config.wheel_options = "火锅|烧烤|拉面|轻食";
            g.reload_wheel_config();
            assert(g.handle_h_swipe(1) && g.whl_mode_ == 0);
            const int win = g.whl_alt_final_;
            assert(g.whl_items_.size() == n);
            for (int i = 0; i < 76; ++i) { us += 30000; g.tick_wheel(); }
            assert(!g.whl_spinning_);
            const float frac = wrap_angle(1.5f*kPi-g.whl_angle_) * n/kTwoPi;
            assert(std::abs(frac-win-.5f)<.001f);
            assert(watch_game::snapshot().wheel_plays == n-1);
        }
        g.trigger_wheel_spin(); us += 2300000; g.tick_wheel();
        capture("wheel");
        g.set_wheel_mode(1);
        auto yesno = g.whl_items_;
        g.reload_wheel_config();
        assert(g.whl_items_ == yesno);
        for (auto entry : {Entry::Dice, Entry::Coin}) {
            g.open_game_direct(entry, true);
            for (int i = 0; i < 36; ++i) g.tick_wheel();
            capture(entry == Entry::Dice ? "dice" : "coin");
        }
        assert(watch_game::snapshot().wheel_plays == 10);
        puts("OK 2-8 slices, config change mid-spin, dice, coin");
        verify_leaderboard(g);
        capture("records");
        for (int i = 0; i < 6; ++i) {
            g.record_detail_idx_ = i;
            g.open_view(Game::View::RecordDetail);
            if (i == 5) capture("history");
            assert(g.handle_back());
        }
        oom = true;
        for (auto entry : {Entry::Snake,Entry::Pin,Entry::Wheel}) {
            g.open_game_direct(entry, true);
            g.move_dir(1);
            g.handle_h_swipe(1);
            g.reload_wheel_config();
        }
        oom = false;
        for (int i = 0; i < 120; ++i) {
            g.open_game_direct(Entry(i%10));
            lv_obj_update_layout(g.root_);
            lv_tick_inc(34); lv_timer_handler();
        }
        assert(g.on_exit("", ""));
        lv_screen_load(original);
        Display::get_instance().drain();
    }
    puts("OK records, PSRAM failure, 120 view changes and destruction");
    measure_games();
    lv_deinit();
}
