// Run via python tools/test_vocat_island.py. Dependencies are generated in build/.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <atomic>
#include <cassert>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// Platform fakes. Drive the registered callback on a deterministic microsecond clock.
#if defined(_MSC_VER) && !defined(__clang__)
#define __builtin_bswap16 _byteswap_ushort
#endif
static int64_t now_us = 10'000'000;
static int64_t esp_timer_get_time() { return now_us; }
struct gfx_disp_t { unsigned refreshed = 0; };
constexpr int GFX_LABEL_LONG_SCROLL = 1, GFX_OBJ_TYPE_LABEL = 1;
struct gfx_timer_t {
    void (*timer_cb)(void *) = nullptr;
    void *user_data = nullptr;
    int period = 0, resets = 0;
    bool running = false;
};
struct gfx_label_t {
    struct { bool scrolling = true; int offset = 0, step = 0, speed = 0; gfx_timer_t *timer = nullptr; } scroll;
    struct { int offset = 0; } render;
    struct { int long_mode = GFX_LABEL_LONG_SCROLL, text_width = 0; } text;
};
struct gfx_obj_t {
    int type = GFX_OBJ_TYPE_LABEL;
    gfx_label_t *src = nullptr;
    struct { int width = 0; } geometry;
    int invalidations = 0;
};
void gfx_timer_set_period(gfx_timer_t *t, int ms) { t->period = ms; }
void gfx_timer_reset(gfx_timer_t *t) { ++t->resets; }
void gfx_timer_pause(gfx_timer_t *t) { t->running = false; }
void gfx_timer_resume(gfx_timer_t *t) { t->running = true; }
void gfx_obj_invalidate(gfx_obj_t *o) { ++o->invalidations; }
struct TimerStub {
    void (*callback)(void *) = nullptr;
    void *ctx = nullptr;
    bool running = false;
    unsigned resumes = 0;
};
using gfx_timer_handle_t = TimerStub *;
using gfx_handle_t = TimerStub *;
struct Native { gfx_disp_t *gfx_disp; gfx_handle_t gfx_handle; };
using emote_handle_t = Native *;
static TimerStub *gfx_timer_create(TimerStub *t, void (*callback)(void *), int, void *ctx)
{
    if (t) *t = {callback, ctx, true, 0};
    return t;
}
static void gfx_timer_pause(TimerStub *t) { t->running = false; }
static void gfx_timer_resume(TimerStub *t) { t->running = true; ++t->resumes; }

#include "status_island.hpp"
extern "C" void brookesia_gfx_refresh_island(gfx_disp_t *d) { ++d->refreshed; }
using namespace esp_brookesia::expression;
using namespace island;

namespace watch_alarm {
struct NotificationItem { uint32_t id; int64_t created_us; };
static std::mutex s_mu;
static std::vector<NotificationItem> s_notifications;
struct AlarmManager {
    static AlarmManager &get_instance() { static AlarmManager a; return a; }
    std::optional<NotificationItem> recent_notification() const;
};
#include "recent.inc"
}

namespace media { enum class DownloadState { None, Downloading }; }
struct Session {
    std::atomic<uint32_t> s_notice_id{0}, s_view_epoch{0};
    std::atomic<Item> s_choice{Item::Clock};
    struct {
        uint32_t epoch = 0;
        uint32_t viewing_epoch() const { return epoch; }
    } cloud;
    enum class O { Idle, Downloading, Verifying };
    struct {
        O ota_stage = O::Idle;
        bool ota_ready_to_install = false, internet_offline = false;
        std::string xiaozhi_state;
    } cs;
    struct {
        bool is_countdown = false, is_pomodoro = false, running = false;
        unsigned remaining_ms = 0;
    } ts;
    struct { media::DownloadState state = media::DownloadState::None; } dl;
    bool playing = true;
    uint32_t seq = 0;
    std::string packet(const std::string &msg)
    {
        const bool viewing = cloud.epoch != 0;
#include "choose.inc"
        ++seq;
#include "encode.inc"
        return std::string(header) + msg;
    }
};

struct Renderer {
    gfx_disp_t display;
    TimerStub timer;
    Native native{&display, &timer};
    StatusIsland s_island;
    uint16_t scratch = 0;
    Renderer() { s_island.strip = &scratch; }
    bool receive(const std::string &message)
    {
        constexpr bool music = true;
        constexpr auto EMOTE_MGR_EVT_IDLE = "idle";
        std::string native_event = "music";
#include "decode.inc"
        s_island.last_text = text;
        s_island.change(&native, items, notice);
        return true;
    }
    void tick(int ms, int half)
    {
        assert(timer.running);
        now_us = s_island.started + ms * 1000;
        const auto previous = display.refreshed;
        timer.callback(timer.ctx);
        assert(s_island.half == half && display.refreshed > previous);
    }
};

namespace prompt_test {
#include "prompts.inc"
#define BROOKESIA_DESCRIBE_TO_STR(x) "sys"
struct Emote {
    TimerStub timer;
    Native native_{nullptr, &timer};
    struct {
        bool strip = true, charge = false;
        Pair items{Item::Clock,Item::Clock};
    } s_island;
    std::vector<std::string> history;
    void function_hide_event_message() {
        s_prompts.clear();
        history.emplace_back("idle");
        s_island.items = {Item::Clock,Item::Clock};
    }
    bool function_set_event_msg(std::string native_event, const std::string &message,
                                Pair items = {Item::Voice,Item::Clock}) {
        constexpr auto EMOTE_MGR_EVT_SYS = "sys", EMOTE_MGR_EVT_BAT = "bat";
        const char *text = message.c_str();
        auto *native = &native_;
        uint32_t notice = 0;
#include "pace.inc"
        (void)notice;
        history.emplace_back(text);
        s_island.items = items;
        return true;
    }
    void advance() { assert(timer.running); now_us += link_hold_ms*1000; timer.callback(timer.ctx); }
};
#undef BROOKESIA_DESCRIBE_TO_STR

void run() {
    Emote dev;
    dev.function_set_event_msg("sys", "@link/检测WiFi中");
    const auto before = dev.timer.resumes;
    s_prompts.on_frame();
    s_prompts.on_frame();
    assert(dev.timer.resumes == before + 1);
    dev.function_set_event_msg("sys", "@link/正在连接");
    dev.function_set_event_msg("sys", "@link/同步时间中");
    dev.function_set_event_msg("sys", "@link/小智已就绪");
    dev.function_set_event_msg("idle", "", {Item::Clock,Item::Clock});
    assert(dev.history.size()==1 && dev.history.back()=="检测WiFi中");
    dev.advance();
    assert(dev.history.size()==2 && dev.history.back()=="小智已就绪");
    dev.advance();
    assert(dev.history.back()=="idle" && !dev.timer.running);
    dev.function_set_event_msg("sys", "@link/离线");
    dev.function_set_event_msg("sys", "@link/离线");
    dev.advance();
    dev.advance();
    assert(dev.history.size()==5 && dev.history.back()=="idle" && !dev.timer.running);
    s_prompts.launch = true;
    launch_ticket.store(333);
    presented_ms.store(0);
    s_prompts.on_frame();
    const auto first = presented_ms.load();
    now_us += 900000;
    s_prompts.on_frame();
    assert(first && presented_ms.load()==first);
    assert(launch_wait_ms(uint32_t(now_us / 1000), first - 85, first)==100);
    dev.function_set_event_msg("sys", "@link/检测WiFi中");
    dev.function_set_event_msg("music", "lyric", {Item::Music,Item::Clock});
    assert(dev.history.size()==5 && launch_ticket.load()==333);
    dev.function_set_event_msg("music", "monitor", {Item::Music,Item::Monitor});
    assert(dev.history.back()=="monitor" && !s_prompts.launch && !launch_ticket.load());
    dev.function_set_event_msg("sys", "@link/时间已同步");
    assert(dev.history.back()=="monitor");
    s_prompts = {};
    puts("OK boot coalescing, duplicate, idle, timeout, monitor preemption, MCP ticket");
}
} // namespace prompt_test

#include "charge_session.hpp"
static void charge_events()
{
    using enum Item;
    battery::ChargeSession session;
    assert(!session.sample(-78, 4120, true, 100, true)); // full, unplugged
    assert(!session.sample(0, 4160, false, 100, true)); // confirm zero current twice
    assert(session.sample(0, 4160, false, 100, true) == 1 && session.full);
    assert(session.sample(-8, 4160, true, 99, false) == 1);
    assert(session.sample(3, 4160, false, 99, false) == 1 && session.full);
    assert(!session.sample(-56, 4030, true, 98, false));
    assert(session.sample(294, 4100, false, 87, false) == 2 && !session.full);
    assert(session.sample(53, 4180, false, -1, false) == 2 && !session.full);
    assert(session.sample(13, 4180, false, 99, false) == 2 && !session.full);
    assert(session.sample(0, 4180, false, 100, true) == 3 && session.full);
    for (int i=0; i<100; ++i) assert(session.sample(0, 4170, false, 100, true)==3);
    assert(!session.sample(-61, 4090, true, 100, true));
    assert(session.sample(35, 4120, false, 100, true)==4 && session.full);
    assert(!session.sample(-75, 4060, true, 100, true));
    assert(session.sample(300, 4160, false, 99, false)==5 && !session.full);
    assert(session.sample(1, 4160, false, 99, true)==6 && session.full);
    Renderer r;
    auto &ui = r.s_island;
    std::array<uint16_t, 360*12+2> area{};
    std::array<uint16_t, 360*12> data{};
    ui.strip = area.data()+1;
    area.front() = area.back() = 0xabab;
    ui.capacity = data.size();
    data.fill(0xffff);
    assert(ui.power_hint(&r.native,std::make_unique<ChargeLabel>()));
    assert(ui.showing().primary==Power);
    auto start = ui.started;
    int pulses = 0;
    bool low = false;
    for (int ms=0; ms<2400; ms+=10) {
        now_us = start + ms*1000;
        if (ms==600) ui.change(&r.native, {Music, Clock});
        if (ms==940) ui.change(&r.native, {Timer, Music});
        assert(r.timer.running && ui.started == start);
        ui.tick();
        assert(ui.showing().primary==Power);
        if (ui.light < 60 && !low) ++pulses;
        low = ui.light < 60;
        for (bool swap : {true, false}) {
            ui.compose(0, 58, 360, 70, data.data(), swap);
            assert(ui.strip[0] == 0xffff && ui.strip[180] != 0xffff);
            assert(area.front()==0xabab && area.back()==0xabab);
        }
    }
    assert(pulses==2);
    now_us = start + 2400000;
    ui.tick();
    assert(!ui.charge && ui.showing().primary==Timer && ui.showing().other==Music);
    assert(ui.power_hint(&r.native, std::make_unique<ChargeLabel>()));
    ui.change(&r.native, {Music, Monitor});
    assert(!ui.charge && !ui.power_hint(&r.native, std::make_unique<ChargeLabel>()));
    ui.change(&r.native, {Clock,Clock});
    assert(ui.power_hint(&r.native, std::make_unique<ChargeLabel>()));
    assert(ui.power_hint(&r.native,nullptr) && !ui.charge);
    r.tick(320,60);
    assert(!r.timer.running);
    puts("OK plugged boot, replug, charge to full, jitter, unplug, two pulses, live restore, priority");
}

static void priority()
{
    using enum Item;
    constexpr Item order[]{Monitor, Notice, Binding, Update, Timer, Music, Download, Network};
    for (unsigned bits = 0; bits < 256; ++bits) {
        unsigned mask = 0;
        std::vector<Item> active;
        for (unsigned i = 0; i < 8; ++i) {
            if (bits & (1u << i)) {
                mask |= bit(order[i]);
                active.push_back(order[i]);
            }
        }
        for (unsigned i = 0; i <= unsigned(Notice); ++i) {
            for (bool new_view : {false, true}) {
                auto expected = active;
                auto selected = std::find(expected.begin(), expected.end(), Item(i));
                if (!new_view && selected != expected.end())
                    std::rotate(expected.begin(), selected, selected + 1);
                expected.insert(expected.end(), 2, Clock);
                const auto pair = island::select(mask, Item(i), new_view);
                assert(pair.primary == expected[0] && pair.other == expected[1]);
                assert(Pair::from(pair.pack()).pack() == pair.pack());
            }
        }
    }
    std::puts("OK 256 masks x 10 choices x 2 camera states");
}

static void playback_and_arrivals()
{
    using enum Item;
    using watch_alarm::s_notifications;
    Session s;
    Renderer r;
    auto &ui = r.s_island;
    auto send = [&](const char *text, Item main, Item other) {
        assert(r.receive(s.packet(text)));
        assert(ui.items.primary == main && ui.items.other == other && ui.last_text == text);
    };
    send("lyric 1", Music, Clock);
    r.tick(0, 60);
    r.tick(48, 54);
    send("lyric 2", Music, Clock);
    r.tick(144, 112);
    r.tick(208, 106);
    r.tick(264, 109);
    r.tick(320, 108);
    send("lyric 3", Music, Clock);
    assert(!r.receive(s.packet("lyric 3")));
    assert(!r.timer.running && r.timer.resumes == 1);
    s.ts = {true, false, true, 2000};
    send("00:02", Timer, Music);
    r.tick(320, 108);
    s.ts.remaining_ms = 1000;
    send("00:01", Timer, Music);
    s.s_choice = Music;
    send("lyric 4", Music, Timer);
    assert(r.timer.resumes == 2);
    s.ts.remaining_ms = 0;
    send("lyric 5", Music, Clock);
    assert(!r.timer.running);

    s_notifications = {{11, now_us}};
    send("alert", Notice, Music);
    assert(s.s_choice == Clock);
    r.tick(320, 108);
    assert(!r.receive(s.packet("alert")));
    assert(!r.timer.running);
    s_notifications.insert(s_notifications.begin(), {12, now_us});
    send("alert", Notice, Music);
    assert(ui.notice_id == 12 && r.timer.resumes == 4);
    r.tick(48, 102);
    r.tick(144, 112);
    r.tick(208, 106);
    r.tick(264, 109);
    r.tick(320, 108);
    s.s_choice = Music;
    send("lyric 6", Music, Notice);
    assert(!r.timer.running);
    s.cloud.epoch = 17;
    send("camera", Monitor, Notice);
    r.tick(320, 108);
    s.s_choice = Notice;
    send("alert", Notice, Monitor);
    assert(!r.timer.running);
    s.cloud.epoch = 18;
    send("camera", Monitor, Notice);
    assert(s.s_choice == Clock);
    s_notifications.insert(s_notifications.begin(), {13, now_us});
    send("camera", Monitor, Notice);
    assert(ui.notice_id == 13 && r.timer.running);
    r.tick(700, 108); // scheduler skipped an entire animation
    assert(!r.timer.running);
    s.cloud.epoch = 0;
    s.s_choice = Notice;
    now_us = s_notifications.front().created_us + 7'999'999;
    send("alert", Notice, Music);
    ++now_us;
    send("lyric 7", Music, Clock);
    assert(ui.notice_id == 0 && s.s_choice == Clock && s_notifications.size() == 3);
    s.playing = false;
    send("", Clock, Clock);
    assert(!ui.spring);
    r.tick(208, 60);
    assert(!r.timer.running);
    s_notifications.clear();
    std::puts("OK lyric/timer suppression, 320 ms spring, repeated notices, monitor, 8 s expiry");
}

static void packet_order()
{
    Session s;
    Renderer r;
    const auto late = s.packet("late");
    auto newest = s.packet("new");
    assert(r.receive(newest) && !r.receive(late) && !r.receive(newest));
    assert(!r.receive("@island/00000003/ff05/00000000/bad"));
    assert(!r.receive("@island/00000003/0005/0000000g/bad"));
    assert(r.s_island.last_sequence == 2 && r.s_island.last_text == "new");
    r.s_island.last_sequence = s.seq = UINT32_MAX - 1;
    auto previous = s.packet("before");
    assert(r.receive(previous) && r.receive(s.packet("rollover")) && !r.receive(previous));
    assert(r.s_island.last_text == "rollover");
    Renderer no_timer;
    no_timer.native.gfx_handle = nullptr;
    assert(no_timer.receive(s.packet("line")) && no_timer.s_island.half == 108);
    std::puts("OK stale, duplicate, malformed and wrapped packets, timer allocation failure");
}

static void published_frames()
{
    constexpr auto a = frame({Item::Music, Item::Timer}, 60);
    constexpr auto b = frame({Item::Monitor, Item::Notice}, 125);
    visible.store(a);
    std::atomic<bool> ready{false};
    std::thread writer([&] {
        while (!ready.load()) std::this_thread::yield();
        for (int i = 0; i < 100000; ++i) visible.store(i % 2 ? a : b);
    });
    ready.store(true);
    for (int i = 0; i < 100000; ++i) {
        const auto v = visible.load();
        const auto pair = Pair::from(uint16_t(v));
        assert(v == a || v == b);
        assert(frame(pair, v >> 16) == v);
    }
    writer.join();
    std::puts("OK concurrent width and item publication");
}

static void strip_bounds()
{
    StatusIsland ui;
    std::array<uint16_t, 360 * 12> source{};
    std::array<uint16_t, 360 * 12 + 2> dest{};
    source[180] = 0x4ac8;
    const auto original = source;
    dest.front() = dest.back() = 0xdeaf;
    ui.strip = dest.data() + 1;
    ui.capacity = source.size();
    ui.items = {Item::Music, Item::Monitor};
    ui.half = 112;
    auto *p = source.data();
    assert(ui.compose(-1, 50, 360, 62, p, false) == p);
    assert(ui.compose(0, 50, 360, 63, p, false) == p);
    assert(ui.compose(0, 24, 360, 36, p, false) == p);
    for (bool swap : {false, true}) {
        assert(ui.compose(0, 50, 360, 62, p, swap) == ui.strip);
        assert(ui.strip[180] == p[180] && ui.strip[181] == (swap ? 0xe418 : 0x18e4));
        assert(ui.strip[0] == 0 && source == original);
        assert(dest.front() == 0xdeaf && dest.back() == 0xdeaf);
    }
    assert(!ui.symbol(Item(255), 10, 10));
    std::puts("OK 12-row strip bounds, RGB565 byte order, foreground preservation");
}

static void layout()
{
    using enum Item;
    static_assert(StatusIsland::ClockTop + 5 + 9 == 64);
    static_assert(StatusIsland::ActivityTop + 12 == 64);
    StatusIsland ui;
    std::array<uint16_t, 360> src{}, dst{};
    ui.strip = dst.data();
    ui.capacity = dst.size();
    const auto row = [&](int y) {
        assert(ui.compose(0, y, 360, y + 1, src.data(), false) == dst.data());
    };
    constexpr uint16_t fill = 0x18e4;
    for (int y = 43; y <= 84; ++y) {
        row(y);
        assert(dst[180] == (y >= 44 && y < 84 ? fill : 0));
        assert(std::all_of(dst.begin(), dst.end(), [](auto pixel) { return !pixel || pixel == fill; }));
    }
    row(64);
    assert(std::count(dst.begin(), dst.end(), fill) == 120 && dst[120] == fill && dst[239] == fill);
    ui.half = 108;
    ui.items = {Music, Clock};
    row(64);
    assert(!dst[71] && dst[72] && dst[287] && !dst[288]);
    assert(std::all_of(dst.begin() + 246, dst.begin() + 288, [](auto v) { return v == fill; }));
    ui.items = {Monitor, Notice};
    unsigned green = 0, gold = 0;
    for (int y = 43; y <= 84; ++y) {
        row(y);
        assert(dst[180] == fill);
        green += unsigned(std::count(dst.begin() + 83, dst.begin() + 103, 0x5714));
        gold += unsigned(std::count(dst.begin() + 257, dst.begin() + 277, 0xfe8d));
    }
    assert(green && gold);
    row(64);
    assert(dst[249] == fill && dst[250] == 0x31c8 && dst[283] == 0x31c8 && dst[284] == fill);
    ui.half = 112;
    for (int y = 43; y < 85; ++y) {
        row(y);
        for (int x = 0; x < 360; ++x) {
            if (!dst[x]) continue;
            const int dx = 2*x - 359, dy = 2*y - 359;
            assert(dx*dx + dy*dy <= 340*340); // at least 10px inside the glass even at peak
        }
    }
    static_assert(StatusIsland::text_width(false) > StatusIsland::text_width(true));
    std::puts("OK centered 120x40 clock, 216x42 activity, safe rim including spring");
}

#include "ticker.inc"
static void ticker()
{
    for (const bool music : {false, true}) {
        for (const bool dual : {false, true}) {
            gfx_obj_t o{};
            gfx_label_t l{};
            gfx_timer_t t{};
            t.user_data = &o;
            o.src = &l;
            o.geometry.width = StatusIsland::text_width(dual);
            l.scroll.timer = &t;
            for (int overflow : {-50, 0, 1, 4, 103, 950}) {
                l.text.text_width = o.geometry.width + overflow;
                l.render.offset = l.scroll.offset = 42;
                const int prev = t.resets;
                brookesia_gfx_start_island_text(&o, music);
                assert(t.resets == prev + 1 && t.period == (music ? 450 : 950));
                assert(!l.render.offset && !l.scroll.offset);
                if (overflow <= 0) {
                    int count = o.invalidations;
                    t.timer_cb(&o);
                    assert(!l.scroll.offset && count == o.invalidations);
                    continue;
                }
                assert(t.running);
                while (l.scroll.offset < overflow) {
                    int expected = std::min(l.scroll.offset + (music ? 3 : 2), overflow);
                    t.timer_cb(&o);
                    assert(l.scroll.offset == expected);
                    t.timer_cb(&o); // no second advance while the renderer is busy
                    assert(l.scroll.offset == expected);
                    if (music && expected == overflow) assert(!t.running);
                    else assert(t.period == (expected == overflow ? 1150 : music ? 30 : 40));
                    l.render.offset = expected;
                }
                if (music) {
                    int before = o.invalidations;
                    for (int i = 0; i < 100; ++i) t.timer_cb(&o);
                    assert(l.scroll.offset == overflow && !t.running && before == o.invalidations);
                } else {
                    t.timer_cb(&o);
                    assert(!l.scroll.offset && t.period == 850);
                }
            }
        }
    }
    std::puts("OK island ticker: new lines, short text, delayed renderer, lyrics hold at end, notices repeat");
}

static void marquee_ticker()
{
    gfx_obj_t o{};
    gfx_label_t l{};
    gfx_timer_t t{};
    t.user_data = &o;
    o.src = &l;
    o.geometry.width = StatusIsland::text_width(false);
    l.scroll.timer = &t;

    // Short track banner (period <= 0 or fits within view): stays paused.
    l.text.text_width = o.geometry.width - 10;
    brookesia_gfx_start_island_marquee(&o, 0);
    assert(!t.running && l.scroll.offset == 0);

    // Long track banner: seamless circular modulo wrap across tail + gap + head.
    constexpr int32_t single_w = 240;
    constexpr int32_t gap_w = 36;
    constexpr int32_t period = single_w + gap_w;
    l.text.text_width = single_w + gap_w + single_w;
    l.scroll.scrolling = true;
    l.render.offset = l.scroll.offset = 99;
    brookesia_gfx_start_island_marquee(&o, period);
    assert(t.running && t.period == 450 && l.scroll.offset == 0 && l.render.offset == 0);

    int32_t expected = 0;
    bool wrapped = false;
    for (int step = 0; step < 300; ++step) {
        expected += 2;
        if (expected >= period) {
            expected -= period;
            wrapped = true;
        }
        t.timer_cb(&o);
        assert(l.scroll.offset == expected && t.period == 28 && t.running);
        // Renderer still busy: must not double-step.
        t.timer_cb(&o);
        assert(l.scroll.offset == expected);
        l.render.offset = l.scroll.offset;
    }
    assert(wrapped);
    std::puts("OK island marquee: seamless modulo wrap, continuous speed, renderer-busy lockstep");
}
#include <string_view>
#include "captions.inc"
int main()
{
    assert(translate_agent_speaking_text("% Custom.Conversation.End...").empty());
    assert(translate_agent_speaking_text("% Custom.Unknown.Tool...").empty());
    assert(translate_agent_speaking_text("% Custom.Wheel.Configure...") == "设置转盘中");
    assert(translate_agent_speaking_text("% Custom.Music.Like...") == "收藏歌曲中");
    assert(translate_agent_speaking_text("% Service.Device.GetCameraDeviceInfos...") == "查询设备信息中");
    assert(translate_agent_speaking_text("% Custom.Camera.TakePhoto...") == "正在打开摄像头...");
    assert(translate_agent_speaking_text("% Custom.App.Open...") == "打开应用中");
    assert(translate_agent_speaking_text("MCP 是什么") == "MCP 是什么");
    assert(translate_agent_speaking_text("80%") == "80%");
    assert(translate_agent_speaking_text("talk") == "talk");
    puts("OK tool captions, end/unknown suppression, ordinary speech");
    static_assert(link_hold_ms >= 320);
    static_assert(launch_wait_ms(100, 100, 0) == 1000);
    static_assert(launch_wait_ms(1100, 100, 170) == 70);
    static_assert(launch_wait_ms(1170, 100, 170) == 0);
    static_assert(launch_wait_ms(2100, 100, 0) == 0);
    static_assert(launch_wait_ms(500, 0xffffff00, 0xffffff80) == 372);
    prompt_test::run();
    charge_events();
    ticker();
    marquee_ticker();
    priority();
    playback_and_arrivals();
    packet_order();
    published_frames();
    strip_bounds();
    layout();
}
