#include "modules/audio/media_focus.hpp"
#include "memo_woodfish.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "private/utils.hpp"
#include "private/detached_task.hpp"
#include "brookesia/hal_interface/interface.hpp"
#include "brookesia/hal_interface/interfaces/audio/codec_player.hpp"
#include "modules/ai_agents.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"
#include "modules/memo/memo_manager.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;

extern bool ai_agents_is_any_music_playing();

using namespace esp_brookesia;

namespace {

inline lv_color_t col(uint32_t hex)
{
    return lv_color_hex(hex);
}

/* Synthesized 60 ms crisp wooden-fish knock (mono float @ 48 kHz = 2,880 samples = 11.5 KB in PSRAM).
   Mixed through a 6-voice polyphonic 10 ms streaming worker so rapid taps stay crisp and discrete
   without dropping clicks or reopening PA on every tap. */
constexpr uint32_t kKnockRate = 48000;
constexpr size_t kKnockFrames = 2880;      /* 60 ms */
constexpr size_t kKnockChunkFrames = 480;  /* 10 ms low-latency mix quantum */
constexpr int kMaxKnockVoices = 6;
constexpr int kKnockIdleHoldChunks = 120;  /* Hold PA open 1.2 s for instant back-to-back taps */

float *s_knock_wave = nullptr;
std::atomic<uint32_t> s_knock_pending{0};
std::atomic<bool> s_knock_worker_active{false};
std::atomic<bool> s_knock_abort{false};

float *ensure_knock_wave()
{
    if (s_knock_wave != nullptr) return s_knock_wave;
    auto *buf = static_cast<float *>(heap_caps_malloc(kKnockFrames * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) return nullptr;

    constexpr float kTwoPi = 6.28318530718f;
    for (size_t i = 0; i < kKnockFrames; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kKnockRate);
        /* Crisp 1.0 ms mallet attack + clean 5 ms tail fade to guarantee zero DC pop */
        float env = 1.0f;
        if (i < 48) {
            env = static_cast<float>(i) / 48.0f;
        } else if (i > kKnockFrames - 240) {
            env = static_cast<float>(kKnockFrames - i) / 240.0f;
        }
        /* Hollow rosewood cavity modes with crisp mallet transient so fast taps separate cleanly */
        const float body = 0.58f * std::sinf(kTwoPi * 580.0f * t) * std::expf(-58.0f * t);
        const float overtone = 0.28f * std::sinf(kTwoPi * 1190.0f * t) * std::expf(-95.0f * t);
        const float click = 0.28f * std::sinf(kTwoPi * 2450.0f * t) * std::expf(-260.0f * t);
        buf[i] = std::clamp((body + overtone + click) * env, -0.95f, 0.95f);
    }
    s_knock_wave = buf;
    return s_knock_wave;
}

bool woodfish_audio_blocked()
{
    const auto &gs = GeneralServices::get_instance();
    return s_knock_abort.load(std::memory_order_acquire) ||
           gs.is_muted() || gs.user_volume(60) == 0 ||
           !watch_audio::can_start_music() || ai_agents_is_any_music_playing() ||
           watch_intercom::foreground_call() ||
           watch_alarm::AlarmManager::get_instance().is_ringing();
}

void woodfish_audio_worker(void *)
{
    auto *wave = ensure_knock_wave();
    auto *chunk = static_cast<int32_t *>(heap_caps_malloc(
        kKnockChunkFrames * 2 * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (wave && chunk && !woodfish_audio_blocked()) {
        auto player = hal::acquire_first_interface<hal::audio::CodecPlayerIface>();
        if (player && player->open({32, 2, kKnockRate})) {
            player->set_playback_silenced(false);
            player->set_pa_on_off(true);

            int voice_pos[kMaxKnockVoices];
            for (int v = 0; v < kMaxKnockVoices; ++v) voice_pos[v] = static_cast<int>(kKnockFrames);
            int idle_chunks = 0;

            while (!woodfish_audio_blocked()) {
                uint32_t taps = s_knock_pending.exchange(0, std::memory_order_acq_rel);
                if (taps > 3) taps = 3;
                for (uint32_t k = 0; k < taps; ++k) {
                    int slot = -1;
                    int oldest_slot = 0;
                    int oldest_pos = -100000;
                    for (int v = 0; v < kMaxKnockVoices; ++v) {
                        if (voice_pos[v] >= static_cast<int>(kKnockFrames)) {
                            slot = v;
                            break;
                        }
                        if (voice_pos[v] > oldest_pos) {
                            oldest_pos = voice_pos[v];
                            oldest_slot = v;
                        }
                    }
                    if (slot < 0) slot = oldest_slot;
                    /* Stagger multiple taps landing in the same 10 ms frame slightly so each attack stays distinct */
                    voice_pos[slot] = -static_cast<int>(k * 144u);
                    idle_chunks = 0;
                }

                bool any_active = false;
                for (int v = 0; v < kMaxKnockVoices; ++v) {
                    if (voice_pos[v] < static_cast<int>(kKnockFrames)) {
                        any_active = true;
                        break;
                    }
                }

                if (any_active) {
                    idle_chunks = 0;
                    for (size_t i = 0; i < kKnockChunkFrames; ++i) {
                        float mix = 0.0f;
                        for (int v = 0; v < kMaxKnockVoices; ++v) {
                            const int p = voice_pos[v];
                            if (p >= 0 && p < static_cast<int>(kKnockFrames)) {
                                mix += wave[p];
                                voice_pos[v] = p + 1;
                            } else if (p < 0) {
                                voice_pos[v] = p + 1;
                            }
                        }
                        /* Soft tanh-like saturation keeps stacked rapid knocks punchy without clipping */
                        const float shaped = (mix > 0.92f) ? (0.92f + 0.06f * std::tanhf((mix - 0.92f) * 3.0f))
                                           : (mix < -0.92f) ? (-0.92f + 0.06f * std::tanhf((mix + 0.92f) * 3.0f))
                                                            : mix;
                        const int32_t s = static_cast<int32_t>(shaped * 1450000000.0f);
                        chunk[2 * i] = s;
                        chunk[2 * i + 1] = s;
                    }
                } else {
                    if (++idle_chunks > kKnockIdleHoldChunks) {
                        break;
                    }
                    std::memset(chunk, 0, kKnockChunkFrames * 2 * sizeof(int32_t));
                }

                if (!player->write_data(reinterpret_cast<const uint8_t *>(chunk),
                                        kKnockChunkFrames * 2 * sizeof(int32_t))) {
                    break;
                }
            }
            player->close();
        }
    }
    if (chunk) heap_caps_free(chunk);
    s_knock_worker_active.store(false, std::memory_order_release);

    /* Race guard: if a tap arrived right as we exited, re-trigger immediately. */
    if (s_knock_pending.load(std::memory_order_acquire) > 0 && !woodfish_audio_blocked()) {
        if (!s_knock_worker_active.exchange(true, std::memory_order_acq_rel)) {
            if (watch_tasks::start_detached(woodfish_audio_worker, "wf_audio", 6144, nullptr, 6, 0) != pdPASS) {
                s_knock_worker_active.store(false, std::memory_order_release);
                s_knock_pending.store(0, std::memory_order_release);
            }
        }
    }
}

} // namespace

/* ============================================================================
 * ScreenMemo (Voice Memos / Quick Notes)
 * ========================================================================== */

ScreenMemo::ScreenMemo()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Memo))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
        rendered_rev_ = 0;
        if (is_active_.load(std::memory_order_acquire)) {
            rebuild_list();
        }
    });
}

ScreenMemo::~ScreenMemo()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    clear_voice_timers();
    destroy_ui();
}

void ScreenMemo::clear_voice_timers()
{
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    if (voice_anim_timer_) {
        lv_timer_delete(voice_anim_timer_);
        voice_anim_timer_ = nullptr;
    }
}

void ScreenMemo::schedule_voice_reset(uint32_t delay_ms)
{
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    voice_reset_timer_ = lv_timer_create([](lv_timer_t *tmr) {
        auto *self = static_cast<ScreenMemo *>(lv_timer_get_user_data(tmr));
        if (!self) return;
        self->voice_reset_timer_ = nullptr;
        if (self->voice_state_ == VoiceUiState::Notice && !self->voice_holding_) {
            self->set_voice_ui_state(VoiceUiState::Idle);
        }
    }, delay_ms, this);
    if (voice_reset_timer_) lv_timer_set_repeat_count(voice_reset_timer_, 1);
}

bool ScreenMemo::owns_drag_at(const lv_point_t &point) const
{
    if (voice_holding_) return true;
    if (voice_btn_) {
        lv_area_t area{};
        lv_obj_get_coords(voice_btn_, &area);
        if (point.x >= area.x1 - 12 && point.x <= area.x2 + 12 &&
            point.y >= area.y1 - 12 && point.y <= area.y2 + 12) {
            return true;
        }
    }
    return false;
}

void ScreenMemo::build_ui()
{
    const auto &t = watch_ui::theme();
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

    /* Top pill: y=22, w=128, h=26 -> r_corner = 170.5 <= 172 */
    top_pill_ = watch_ui::create_top_pill(panel_, "语音便签", 22, 128, &top_lbl_, false);
    if (top_pill_) lv_obj_set_height(top_pill_, 26);

    /* Scrollable memo list viewport above bottom voice control: y=54..234 */
    list_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(list_);
    lv_obj_set_size(list_, round_ui::kScreenSize, 180);
    lv_obj_set_pos(list_, 0, 54);
    lv_obj_set_flex_flow(list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list_, 8, 0);
    lv_obj_set_style_pad_top(list_, 4, 0);
    lv_obj_set_style_pad_bottom(list_, 18, 0);
    lv_obj_add_flag(list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    empty_lbl_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(empty_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(empty_lbl_, col(t.text_sub), 0);
    lv_obj_set_style_text_align(empty_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(empty_lbl_, 6, 0);
    lv_obj_set_width(empty_lbl_, 236);
    lv_label_set_text(empty_lbl_, "暂无便签\n长按下方麦克风记便签\n或对小智说: 帮我记一下...");
    lv_obj_align(empty_lbl_, LV_ALIGN_TOP_MID, 0, 108);

    /* Inline voice status hint right above bottom circular mic button */
    voice_status_lbl_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(voice_status_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(voice_status_lbl_, col(t.text_sub), 0);
    lv_obj_set_width(voice_status_lbl_, 228);
    lv_label_set_long_mode(voice_status_lbl_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(voice_status_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(voice_status_lbl_, "长按说话记便签");
    lv_obj_align(voice_status_lbl_, LV_ALIGN_TOP_MID, 0, 240);

    /* Bottom-center pulsing ring (74x74, center=(180,298), r_max=155 <= 172) */
    voice_ring_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(voice_ring_);
    lv_obj_set_size(voice_ring_, 74, 74);
    lv_obj_set_pos(voice_ring_, (round_ui::kScreenSize - 74) / 2, 261);
    lv_obj_set_style_radius(voice_ring_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(voice_ring_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(voice_ring_, 3, 0);
    lv_obj_set_style_border_color(voice_ring_, col(t.accent), 0);
    lv_obj_set_style_border_opa(voice_ring_, LV_OPA_40, 0);
    lv_obj_remove_flag(voice_ring_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(voice_ring_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(voice_ring_, LV_OBJ_FLAG_HIDDEN);

    /* Bottom-center circular microphone button (60x60, center=(180,298), r_max=148 <= 172) */
    voice_btn_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(voice_btn_);
    lv_obj_set_size(voice_btn_, 60, 60);
    lv_obj_set_pos(voice_btn_, (round_ui::kScreenSize - 60) / 2, 268);
    lv_obj_set_style_radius(voice_btn_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(voice_btn_, col(t.accent), 0);
    lv_obj_set_style_bg_opa(voice_btn_, LV_OPA_COVER, 0);
    lv_obj_add_flag(voice_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(voice_btn_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(voice_btn_, 12);

    /* Crisp vector microphone glyph shown when idle */
    voice_mic_wrap_ = lv_obj_create(voice_btn_);
    lv_obj_remove_style_all(voice_mic_wrap_);
    lv_obj_set_size(voice_mic_wrap_, 32, 34);
    lv_obj_center(voice_mic_wrap_);
    lv_obj_remove_flag(voice_mic_wrap_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(voice_mic_wrap_, LV_OBJ_FLAG_SCROLLABLE);

    voice_mic_head_ = lv_obj_create(voice_mic_wrap_);
    lv_obj_remove_style_all(voice_mic_head_);
    lv_obj_set_size(voice_mic_head_, 12, 18);
    lv_obj_set_style_radius(voice_mic_head_, 6, 0);
    lv_obj_set_style_bg_color(voice_mic_head_, col(t.accent_fg), 0);
    lv_obj_set_style_bg_opa(voice_mic_head_, LV_OPA_COVER, 0);
    lv_obj_align(voice_mic_head_, LV_ALIGN_TOP_MID, 0, 2);
    lv_obj_remove_flag(voice_mic_head_, LV_OBJ_FLAG_CLICKABLE);

    voice_mic_arc_ = lv_arc_create(voice_mic_wrap_);
    lv_obj_remove_style_all(voice_mic_arc_);
    lv_obj_set_size(voice_mic_arc_, 22, 22);
    lv_arc_set_bg_angles(voice_mic_arc_, 0, 180);
    lv_arc_set_angles(voice_mic_arc_, 0, 0);
    lv_obj_set_style_arc_width(voice_mic_arc_, 2, LV_PART_MAIN);
    lv_obj_set_style_arc_color(voice_mic_arc_, col(t.accent_fg), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(voice_mic_arc_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(voice_mic_arc_, true, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(voice_mic_arc_, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(voice_mic_arc_, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_align(voice_mic_arc_, LV_ALIGN_TOP_MID, 0, 3);
    lv_obj_remove_flag(voice_mic_arc_, LV_OBJ_FLAG_CLICKABLE);

    voice_mic_stem_ = lv_obj_create(voice_mic_wrap_);
    lv_obj_remove_style_all(voice_mic_stem_);
    lv_obj_set_size(voice_mic_stem_, 2, 6);
    lv_obj_set_style_bg_color(voice_mic_stem_, col(t.accent_fg), 0);
    lv_obj_set_style_bg_opa(voice_mic_stem_, LV_OPA_COVER, 0);
    lv_obj_align(voice_mic_stem_, LV_ALIGN_TOP_MID, 0, 24);
    lv_obj_remove_flag(voice_mic_stem_, LV_OBJ_FLAG_CLICKABLE);

    voice_mic_base_ = lv_obj_create(voice_mic_wrap_);
    lv_obj_remove_style_all(voice_mic_base_);
    lv_obj_set_size(voice_mic_base_, 12, 2);
    lv_obj_set_style_radius(voice_mic_base_, 1, 0);
    lv_obj_set_style_bg_color(voice_mic_base_, col(t.accent_fg), 0);
    lv_obj_set_style_bg_opa(voice_mic_base_, LV_OPA_COVER, 0);
    lv_obj_align(voice_mic_base_, LV_ALIGN_TOP_MID, 0, 30);
    lv_obj_remove_flag(voice_mic_base_, LV_OBJ_FLAG_CLICKABLE);

    /* 5 animated equalizer bars shown while holding/listening (matches Music voice search) */
    static constexpr int kBarIdleH[5] = {8, 16, 26, 16, 8};
    for (int i = 0; i < 5; ++i) {
        lv_obj_t *bar = lv_obj_create(voice_btn_);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 4, kBarIdleH[i]);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_bg_color(bar, col(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_align(bar, LV_ALIGN_CENTER, (i - 2) * 7, 0);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
        voice_bars_[i] = bar;
    }

    lv_obj_add_event_cb(voice_btn_, [](lv_event_t *e) {
        const auto code = lv_event_get_code(e);
        auto *self = static_cast<ScreenMemo *>(lv_event_get_user_data(e));
        if (!self) return;
        if (code == LV_EVENT_PRESSED) {
            self->start_voice_memo_hold();
        } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            self->release_voice_memo_hold();
        }
    }, LV_EVENT_ALL, this);

    apply_theme_styles();
}

void ScreenMemo::destroy_ui()
{
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = top_pill_ = top_lbl_ = list_ = empty_lbl_ = nullptr;
    voice_status_lbl_ = voice_ring_ = voice_btn_ = nullptr;
    voice_mic_wrap_ = voice_mic_head_ = voice_mic_arc_ = voice_mic_stem_ = voice_mic_base_ = nullptr;
    for (int i = 0; i < 5; ++i) voice_bars_[i] = nullptr;
    rendered_rev_ = 0;
    applied_theme_ = 0xFFFFFFFFu;
}

void ScreenMemo::set_voice_ui_state(VoiceUiState st, const char *status_text, uint32_t custom_col)
{
    voice_state_ = st;
    const auto &t = watch_ui::theme();
    const bool active_wave = (st == VoiceUiState::Listening || st == VoiceUiState::Recognizing);
    const uint32_t disc_col = (st == VoiceUiState::Listening) ? t.danger : t.accent;
    const uint32_t fg_col = (st == VoiceUiState::Listening) ? 0xFFFFFF : t.accent_fg;

    if (voice_btn_) {
        lv_obj_set_style_bg_color(voice_btn_, col(disc_col), 0);
    }
    if (voice_mic_wrap_) {
        lv_obj_set_flag(voice_mic_wrap_, LV_OBJ_FLAG_HIDDEN, active_wave);
        if (voice_mic_head_) lv_obj_set_style_bg_color(voice_mic_head_, col(fg_col), 0);
        if (voice_mic_arc_) lv_obj_set_style_arc_color(voice_mic_arc_, col(fg_col), LV_PART_MAIN);
        if (voice_mic_stem_) lv_obj_set_style_bg_color(voice_mic_stem_, col(fg_col), 0);
        if (voice_mic_base_) lv_obj_set_style_bg_color(voice_mic_base_, col(fg_col), 0);
    }
    for (int i = 0; i < 5; ++i) {
        if (voice_bars_[i]) {
            lv_obj_set_flag(voice_bars_[i], LV_OBJ_FLAG_HIDDEN, !active_wave);
            lv_obj_set_style_bg_color(voice_bars_[i], col(fg_col), 0);
        }
    }
    if (voice_ring_) {
        if (active_wave) {
            lv_obj_set_style_border_color(voice_ring_, col(st == VoiceUiState::Listening ? t.danger : t.accent), 0);
            lv_obj_remove_flag(voice_ring_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(voice_ring_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (voice_status_lbl_) {
        const char *txt = status_text;
        uint32_t txt_col = custom_col;
        if (st == VoiceUiState::Idle) {
            if (!txt) txt = "长按说话记便签";
            if (!txt_col) txt_col = t.text_sub;
        } else if (st == VoiceUiState::Listening) {
            if (!txt) txt = "正在收音，松开保存";
            if (!txt_col) txt_col = t.danger;
        } else if (st == VoiceUiState::Recognizing) {
            if (!txt) txt = "正在识别便签...";
            if (!txt_col) txt_col = t.accent;
        } else {
            if (!txt) txt = "请先绑定小智后使用";
            if (!txt_col) txt_col = t.warn;
        }
        const std::string clean = watch_ui::sanitize_text(txt, &font_ui_14);
        lv_label_set_text(voice_status_lbl_, clean.empty() ? txt : clean.c_str());
        lv_obj_set_style_text_color(voice_status_lbl_, col(txt_col), 0);
    }

    if (active_wave) {
        if (!voice_anim_timer_) {
            voice_anim_timer_ = lv_timer_create([](lv_timer_t *tm) {
                if (auto *self = static_cast<ScreenMemo *>(lv_timer_get_user_data(tm))) {
                    self->tick_voice_anim();
                }
            }, 85, this);
        }
        lv_timer_resume(voice_anim_timer_);
    } else if (voice_anim_timer_) {
        lv_timer_pause(voice_anim_timer_);
    }
}

void ScreenMemo::tick_voice_anim()
{
    if (!is_active_.load(std::memory_order_acquire)) {
        if (voice_anim_timer_) lv_timer_pause(voice_anim_timer_);
        return;
    }
    ++voice_anim_tick_;
    if (voice_state_ == VoiceUiState::Listening) {
        static constexpr int kWave[8] = {8, 14, 22, 28, 24, 18, 11, 20};
        for (int i = 0; i < 5; ++i) {
            if (voice_bars_[i]) {
                lv_obj_set_height(voice_bars_[i], kWave[(voice_anim_tick_ + i * 2) & 7]);
            }
        }
        if (voice_ring_) {
            const uint8_t ph = voice_anim_tick_ & 7;
            const lv_opa_t opa = (ph < 4) ? static_cast<lv_opa_t>(70 + ph * 45)
                                          : static_cast<lv_opa_t>(205 - (ph - 4) * 45);
            const int bw = (ph == 2 || ph == 3) ? 4 : 2;
            lv_obj_set_style_border_opa(voice_ring_, opa, 0);
            lv_obj_set_style_border_width(voice_ring_, bw, 0);
        }
    } else if (voice_state_ == VoiceUiState::Recognizing) {
        static constexpr int kCalm[4] = {10, 15, 20, 15};
        for (int i = 0; i < 5; ++i) {
            if (voice_bars_[i]) {
                lv_obj_set_height(voice_bars_[i], kCalm[(voice_anim_tick_ + i) & 3]);
            }
        }
        if (voice_ring_) {
            lv_obj_set_style_border_opa(voice_ring_, (voice_anim_tick_ & 2) ? LV_OPA_60 : LV_OPA_30, 0);
            lv_obj_set_style_border_width(voice_ring_, 2, 0);
        }
    }
}

void ScreenMemo::start_voice_memo_hold()
{
    if (voice_holding_) return;
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    voice_holding_ = true;
    voice_anim_tick_ = 0;
    set_voice_ui_state(VoiceUiState::Listening, "正在收音，松开保存");

    const bool started = ai_agents_start_voice_memo(
        [this](const std::string &status, bool finished) {
            if (!is_active_.load(std::memory_order_acquire)) return;
            if (finished) {
                voice_holding_ = false;
                set_voice_ui_state(VoiceUiState::Notice, status.empty() ? "语音记便签失败" : status.c_str());
                schedule_voice_reset(2200);
            } else {
                set_voice_ui_state(VoiceUiState::Recognizing, status.empty() ? "正在识别便签..." : status.c_str());
            }
        },
        [this](const std::string &memo_text) {
            const uint16_t id = watch_memo::MemoManager::get_instance().add(memo_text);
            if (!is_active_.load(std::memory_order_acquire)) return;
            voice_holding_ = false;
            rendered_rev_ = 0;
            rebuild_list();
            const auto &th = watch_ui::theme();
            set_voice_ui_state(VoiceUiState::Notice, id > 0 ? "已保存便签" : "保存失败",
                               id > 0 ? th.success : th.danger);
            schedule_voice_reset(1600);
        });
    if (!started) {
        voice_holding_ = false;
    }
}

void ScreenMemo::release_voice_memo_hold()
{
    if (!voice_holding_) return;
    voice_holding_ = false;
    set_voice_ui_state(VoiceUiState::Recognizing, "正在识别便签...");
    ai_agents_release_voice_memo();
}

void ScreenMemo::reset_voice_ui(bool cancel_agent)
{
    voice_holding_ = false;
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    set_voice_ui_state(VoiceUiState::Idle);
    if (cancel_agent) {
        ai_agents_cancel_voice_memo();
    }
}

void ScreenMemo::apply_theme_styles()
{
    if (!root_) return;
    applied_theme_ = static_cast<uint32_t>(watch_ui::current_theme_id());
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(root_);
    if (panel_) watch_ui::apply_screen_bg(panel_);
    watch_ui::restyle_top_pill(top_pill_, top_lbl_, false);
    if (voice_state_ == VoiceUiState::Idle) {
        set_voice_ui_state(VoiceUiState::Idle);
    }
    if (empty_lbl_) lv_obj_set_style_text_color(empty_lbl_, col(t.text_sub), 0);
}

void ScreenMemo::rebuild_list()
{
    if (!list_) return;
    auto &mm = watch_memo::MemoManager::get_instance();
    const uint32_t rev = mm.revision();
    if (rev == rendered_rev_) return;
    rendered_rev_ = rev;

    const auto items = mm.list();
    const auto &t = watch_ui::theme();
    lv_obj_clean(list_);

    if (top_lbl_) {
        char hbuf[32];
        const size_t undone = mm.undone_count();
        if (undone > 0) {
            std::snprintf(hbuf, sizeof(hbuf), "便签 · %u待办", static_cast<unsigned>(undone));
        } else {
            std::snprintf(hbuf, sizeof(hbuf), "语音便签");
        }
        lv_label_set_text(top_lbl_, hbuf);
    }

    if (items.empty()) {
        if (empty_lbl_) lv_obj_remove_flag(empty_lbl_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (empty_lbl_) lv_obj_add_flag(empty_lbl_, LV_OBJ_FLAG_HIDDEN);

    for (const auto &m : items) {
        lv_obj_t *card = lv_obj_create(list_);
        watch_ui::apply_theme_card(card, !m.done, 18);
        watch_ui::apply_theme_press(card);
        lv_obj_set_size(card, 238, LV_SIZE_CONTENT);
        lv_obj_set_style_min_height(card, 50, 0);
        lv_obj_set_style_pad_hor(card, 12, 0);
        lv_obj_set_style_pad_ver(card, 10, 0);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(card, reinterpret_cast<void *>(static_cast<uintptr_t>(m.id)));
        lv_obj_add_event_cb(card, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenMemo *>(lv_event_get_user_data(e));
            auto *c = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !c) return;
            const uint16_t id = static_cast<uint16_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(c)));
            watch_memo::MemoManager::get_instance().toggle_done(id);
            self->rebuild_list();
        }, LV_EVENT_SHORT_CLICKED, this);

        /* Left completion status circle */
        lv_obj_t *chk = lv_obj_create(card);
        lv_obj_remove_style_all(chk);
        lv_obj_set_size(chk, 22, 22);
        lv_obj_set_style_radius(chk, LV_RADIUS_CIRCLE, 0);
        lv_obj_align(chk, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_remove_flag(chk, LV_OBJ_FLAG_CLICKABLE);
        if (m.done) {
            lv_obj_set_style_bg_color(chk, col(t.success), 0);
            lv_obj_set_style_bg_opa(chk, LV_OPA_COVER, 0);
            lv_obj_t *ic = lv_label_create(chk);
            lv_obj_set_style_text_font(ic, &font_icons, 0);
            lv_obj_set_style_text_color(ic, col(0x041A0C), 0);
            lv_label_set_text(ic, WI_CHECK);
            lv_obj_center(ic);
        } else {
            lv_obj_set_style_bg_opa(chk, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(chk, 2, 0);
            lv_obj_set_style_border_color(chk, col(t.accent), 0);
        }

        /* Memo text body */
        const std::string clean = watch_ui::sanitize_text(m.text, &font_ui_14);
        lv_obj_t *txt = lv_label_create(card);
        lv_obj_set_style_text_font(txt, &font_ui_14, 0);
        lv_obj_set_style_text_color(txt, col(m.done ? t.text_sub : t.text), 0);
        lv_obj_set_width(txt, 150);
        lv_label_set_long_mode(txt, LV_LABEL_LONG_WRAP);
        lv_label_set_text(txt, clean.empty() ? m.text.c_str() : clean.c_str());
        lv_obj_align(txt, LV_ALIGN_LEFT_MID, 32, 0);

        /* Compact delete button on right edge */
        lv_obj_t *del = lv_obj_create(card);
        lv_obj_remove_style_all(del);
        lv_obj_set_size(del, 30, 30);
        lv_obj_set_style_radius(del, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(del, col(t.surface_hi), 0);
        lv_obj_set_style_bg_color(del, col(t.danger), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(del, LV_OPA_COVER, 0);
        lv_obj_align(del, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_add_flag(del, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(del, 6);
        lv_obj_set_user_data(del, reinterpret_cast<void *>(static_cast<uintptr_t>(m.id)));
        lv_obj_add_event_cb(del, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            lv_event_stop_bubbling(e);
            auto *self = static_cast<ScreenMemo *>(lv_event_get_user_data(e));
            auto *b = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !b) return;
            const uint16_t id = static_cast<uint16_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(b)));
            watch_memo::MemoManager::get_instance().remove(id);
            self->rebuild_list();
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *del_ic = lv_label_create(del);
        lv_obj_set_style_text_font(del_ic, &font_icons, 0);
        lv_obj_set_style_text_color(del_ic, col(t.text_sub), 0);
        lv_label_set_text(del_ic, WI_CLOSE);
        lv_obj_center(del_ic);
    }
}

bool ScreenMemo::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (!root_) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (applied_theme_ != static_cast<uint32_t>(watch_ui::current_theme_id())) {
        apply_theme_styles();
    }
    reset_voice_ui(false);
    rendered_rev_ = 0;
    rebuild_list();
    lv_screen_load(root_);

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
        }), false, "Failed to activate LVGL display source");
    return true;
}

bool ScreenMemo::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    reset_voice_ui(voice_holding_ || voice_state_ == VoiceUiState::Recognizing);
    if (voice_anim_timer_) lv_timer_pause(voice_anim_timer_);
    if (init_screen_) {
        lv_screen_load(init_screen_);
    }
    return true;
}

/* ============================================================================
 * ScreenWoodfish (Electronic Wooden Fish / 电子木鱼)
 * ========================================================================== */

ScreenWoodfish::ScreenWoodfish()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Woodfish))
{
    init_screen_ = lv_screen_active();
    const auto cfg = watch_config::get();
    count_ = cfg.woodfish_count;
    muted_ = cfg.woodfish_muted;
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() { apply_theme_styles(); });
}

ScreenWoodfish::~ScreenWoodfish()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    destroy_ui();
}

void ScreenWoodfish::build_ui()
{
    const auto &t = watch_ui::theme();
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

    /* Top Merit Counter Pill: y=26, w=138, h=30 -> r_corner = 169.3 <= 172 */
    count_pill_ = watch_ui::create_top_pill(panel_, "功德 0", 26, 138, &count_lbl_, false);
    if (count_pill_) lv_obj_set_height(count_pill_, 30);
    if (count_lbl_) {
        lv_obj_set_style_text_font(count_lbl_, &font_ui_20, 0);
        lv_obj_set_style_text_color(count_lbl_, col(0xFFD54F), 0);
    }

    /* Floating "功德 +1" label pool */
    for (int i = 0; i < kFloatSlots; ++i) {
        lv_obj_t *fl = lv_label_create(panel_);
        lv_obj_set_style_text_font(fl, &font_ui_20, 0);
        lv_obj_set_style_text_color(fl, col(0xFFE082), 0);
        lv_label_set_text(fl, "功德 +1");
        lv_obj_align(fl, LV_ALIGN_TOP_MID, 0, 108);
        lv_obj_add_flag(fl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(fl, LV_OBJ_FLAG_CLICKABLE);
        float_lbls_[i] = fl;
    }

    /* Sculpted Wooden Fish clickable stage (center tap zone 212x168) */
    fish_hit_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(fish_hit_);
    lv_obj_set_size(fish_hit_, 212, 168);
    lv_obj_set_pos(fish_hit_, (360 - 212) / 2, 104);
    lv_obj_remove_flag(fish_hit_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(fish_hit_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(fish_hit_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenWoodfish *>(lv_event_get_user_data(e))) {
            if (self->clear_modal_) return;
            self->strike();
        }
    }, LV_EVENT_PRESSED, this);

    /* Rosewood carved wooden fish body (158x112 centered at y=40 inside fish_hit_) */
    fish_body_ = lv_obj_create(fish_hit_);
    lv_obj_remove_style_all(fish_body_);
    lv_obj_set_size(fish_body_, 158, 112);
    lv_obj_set_pos(fish_body_, 27, 40);
    lv_obj_set_style_radius(fish_body_, 56, 0);
    lv_obj_set_style_bg_color(fish_body_, col(0x8B4A1E), 0);
    lv_obj_set_style_bg_opa(fish_body_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(fish_body_, 3, 0);
    lv_obj_set_style_border_color(fish_body_, col(0xB66C36), 0);
    lv_obj_remove_flag(fish_body_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(fish_body_, LV_OBJ_FLAG_SCROLLABLE);

    /* Top warm lacquered dome highlight */
    lv_obj_t *hi = lv_obj_create(fish_body_);
    lv_obj_remove_style_all(hi);
    lv_obj_set_size(hi, 92, 24);
    lv_obj_set_pos(hi, 24, 12);
    lv_obj_set_style_radius(hi, 12, 0);
    lv_obj_set_style_bg_color(hi, col(0xB86E38), 0);
    lv_obj_set_style_bg_opa(hi, LV_OPA_COVER, 0);
    lv_obj_remove_flag(hi, LV_OBJ_FLAG_CLICKABLE);

    /* Carved horizontal acoustic slit */
    lv_obj_t *slit = lv_obj_create(fish_body_);
    lv_obj_remove_style_all(slit);
    lv_obj_set_size(slit, 98, 14);
    lv_obj_set_pos(slit, 56, 56);
    lv_obj_set_style_radius(slit, 7, 0);
    lv_obj_set_style_bg_color(slit, col(0x160A04), 0);
    lv_obj_set_style_bg_opa(slit, LV_OPA_COVER, 0);
    lv_obj_remove_flag(slit, LV_OBJ_FLAG_CLICKABLE);

    /* Circular acoustic resonator eye at left end of slit */
    lv_obj_t *eye = lv_obj_create(fish_body_);
    lv_obj_remove_style_all(eye);
    lv_obj_set_size(eye, 26, 26);
    lv_obj_set_pos(eye, 42, 50);
    lv_obj_set_style_radius(eye, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(eye, col(0x160A04), 0);
    lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
    lv_obj_remove_flag(eye, LV_OBJ_FLAG_CLICKABLE);

    /* Mallet handle + wooden head positioned upper-right */
    mallet_wrap_ = lv_obj_create(fish_hit_);
    lv_obj_remove_style_all(mallet_wrap_);
    lv_obj_set_size(mallet_wrap_, 98, 30);
    lv_obj_set_pos(mallet_wrap_, 102, 8);
    lv_obj_remove_flag(mallet_wrap_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(mallet_wrap_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *stick = lv_obj_create(mallet_wrap_);
    lv_obj_remove_style_all(stick);
    lv_obj_set_size(stick, 76, 8);
    lv_obj_set_pos(stick, 18, 11);
    lv_obj_set_style_radius(stick, 4, 0);
    lv_obj_set_style_bg_color(stick, col(0xD49A5A), 0);
    lv_obj_set_style_bg_opa(stick, LV_OPA_COVER, 0);
    lv_obj_remove_flag(stick, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *head = lv_obj_create(mallet_wrap_);
    lv_obj_remove_style_all(head);
    lv_obj_set_size(head, 26, 26);
    lv_obj_set_pos(head, 0, 2);
    lv_obj_set_style_radius(head, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(head, col(0xE8B474), 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
    lv_obj_remove_flag(head, LV_OBJ_FLAG_CLICKABLE);

    /* Bottom circular-safe pills: y=282..316, x=93..267 -> r_corner = 161.4 <= 172 */
    sound_btn_ = watch_ui::create_solid_pill(panel_, "有声", t.surface, t.text, 82, 34, &sound_lbl_);
    lv_obj_set_pos(sound_btn_, 93, 282);
    lv_obj_add_flag(sound_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sound_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWoodfish *>(lv_event_get_user_data(e));
        if (!self) return;
        self->muted_ = !self->muted_;
        self->update_sound_btn();
        const bool m = self->muted_;
        Display::get_instance().post_backend_task([m]() {
            watch_config::update_and_save([m](watch_config::Config &c) { c.woodfish_muted = m; });
        });
    }, LV_EVENT_SHORT_CLICKED, this);

    reset_btn_ = watch_ui::create_solid_pill(panel_, "清空", t.surface, t.text_sub, 82, 34, &reset_lbl_);
    lv_obj_set_pos(reset_btn_, 185, 282);
    lv_obj_add_flag(reset_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(reset_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWoodfish *>(lv_event_get_user_data(e));
        if (!self) return;
        self->open_clear_modal();
    }, LV_EVENT_SHORT_CLICKED, this);

    apply_theme_styles();
    update_count_label();
    update_sound_btn();
}

void ScreenWoodfish::open_clear_modal()
{
    if (!root_ || clear_modal_) return;
    const auto &t = watch_ui::theme();

    clear_modal_ = lv_obj_create(root_);
    lv_obj_remove_style_all(clear_modal_);
    lv_obj_set_size(clear_modal_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(clear_modal_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(clear_modal_, LV_OPA_70, 0);
    lv_obj_add_flag(clear_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(clear_modal_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(clear_modal_);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 244, 156);
    lv_obj_center(card);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_bg_color(card, col(t.surface), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, col(t.surface_hi), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(card);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, col(t.text), 0);
    lv_label_set_text(title, "清空功德？");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 20);

    lv_obj_t *desc = lv_label_create(card);
    lv_obj_set_style_text_font(desc, &font_ui_14, 0);
    lv_obj_set_style_text_color(desc, col(t.text_sub), 0);
    lv_obj_set_width(desc, 212);
    lv_obj_set_style_text_align(desc, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(desc, "确认将当前功德清零吗");
    lv_obj_align(desc, LV_ALIGN_TOP_MID, 0, 54);

    lv_obj_t *cancel_btn = watch_ui::create_solid_pill(card, "取消", t.surface_hi, t.text, 96, 42);
    lv_obj_align(cancel_btn, LV_ALIGN_BOTTOM_MID, -54, -16);
    lv_obj_add_event_cb(cancel_btn, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenWoodfish *>(lv_event_get_user_data(e))) {
            self->close_clear_modal();
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    lv_obj_t *ok_btn = watch_ui::create_solid_pill(card, "确认清空", t.danger, 0xFFFFFF, 96, 42);
    lv_obj_align(ok_btn, LV_ALIGN_BOTTOM_MID, 54, -16);
    lv_obj_add_event_cb(ok_btn, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWoodfish *>(lv_event_get_user_data(e));
        if (!self) return;
        self->count_ = 0;
        self->unsaved_taps_ = 1;
        self->update_count_label();
        self->persist_count_if_dirty();
        self->close_clear_modal();
    }, LV_EVENT_SHORT_CLICKED, this);
}

void ScreenWoodfish::close_clear_modal()
{
    if (clear_modal_) {
        lv_obj_delete(clear_modal_);
        clear_modal_ = nullptr;
    }
}

void ScreenWoodfish::handle_back()
{
    close_clear_modal();
}

void ScreenWoodfish::destroy_ui()
{
    clear_modal_ = nullptr;
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = count_pill_ = count_lbl_ = fish_hit_ = fish_body_ = mallet_wrap_ = nullptr;
    sound_btn_ = sound_lbl_ = reset_btn_ = reset_lbl_ = nullptr;
    for (int i = 0; i < kFloatSlots; ++i) float_lbls_[i] = nullptr;
    applied_theme_ = 0xFFFFFFFFu;
}

void ScreenWoodfish::apply_theme_styles()
{
    if (!root_) return;
    applied_theme_ = static_cast<uint32_t>(watch_ui::current_theme_id());
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(root_);
    if (panel_) watch_ui::apply_screen_bg(panel_);
    watch_ui::restyle_top_pill(count_pill_, count_lbl_, false);
    if (count_lbl_) lv_obj_set_style_text_color(count_lbl_, col(0xFFD54F), 0);
    update_sound_btn();
    if (reset_btn_) lv_obj_set_style_bg_color(reset_btn_, col(t.surface), 0);
    if (reset_lbl_) lv_obj_set_style_text_color(reset_lbl_, col(t.text_sub), 0);
}

void ScreenWoodfish::update_count_label()
{
    if (!count_lbl_) return;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "功德 %lu", static_cast<unsigned long>(count_));
    lv_label_set_text(count_lbl_, buf);
}

void ScreenWoodfish::update_sound_btn()
{
    const auto &t = watch_ui::theme();
    if (sound_btn_) lv_obj_set_style_bg_color(sound_btn_, col(muted_ ? t.surface : t.surface_hi), 0);
    if (sound_lbl_) {
        lv_obj_set_style_text_color(sound_lbl_, col(muted_ ? t.text_sub : t.text), 0);
        lv_label_set_text(sound_lbl_, muted_ ? "静音" : "有声");
    }
}

void ScreenWoodfish::persist_count_if_dirty()
{
    if (unsaved_taps_ == 0) return;
    unsaved_taps_ = 0;
    const uint32_t cnt = count_;
    Display::get_instance().post_backend_task([cnt]() {
        watch_config::update_and_save([cnt](watch_config::Config &c) { c.woodfish_count = cnt; });
    });
}

void ScreenWoodfish::play_knock_sound()
{
    if (muted_) return;
    s_knock_abort.store(false, std::memory_order_release);
    if (woodfish_audio_blocked()) return;
    s_knock_pending.fetch_add(1, std::memory_order_acq_rel);
    if (!s_knock_worker_active.exchange(true, std::memory_order_acq_rel)) {
        if (watch_tasks::start_detached(woodfish_audio_worker, "wf_audio", 6144, nullptr, 6, 0) != pdPASS) {
            s_knock_worker_active.store(false, std::memory_order_release);
            s_knock_pending.store(0, std::memory_order_release);
        }
    }
}

void ScreenWoodfish::spawn_float_text()
{
    lv_obj_t *fl = float_lbls_[float_cursor_ % kFloatSlots];
    float_cursor_ = (float_cursor_ + 1) % kFloatSlots;
    if (!fl) return;

    static constexpr int kOffsets[kFloatSlots] = {-18, 16, -6, 22};
    const int dx = kOffsets[float_cursor_ % kFloatSlots];
    lv_anim_delete(fl, nullptr);
    lv_obj_remove_flag(fl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(fl, LV_ALIGN_TOP_MID, dx, 108);
    lv_obj_set_style_text_opa(fl, LV_OPA_COVER, 0);

    lv_anim_t ay;
    lv_anim_init(&ay);
    lv_anim_set_var(&ay, fl);
    lv_anim_set_values(&ay, 108, 62);
    lv_anim_set_time(&ay, 540);
    lv_anim_set_path_cb(&ay, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&ay, [](void *obj, int32_t v) {
        lv_obj_set_y(static_cast<lv_obj_t *>(obj), v);
    });
    lv_anim_start(&ay);

    lv_anim_t ao;
    lv_anim_init(&ao);
    lv_anim_set_var(&ao, fl);
    lv_anim_set_values(&ao, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_time(&ao, 540);
    lv_anim_set_exec_cb(&ao, [](void *obj, int32_t v) {
        lv_obj_set_style_text_opa(static_cast<lv_obj_t *>(obj), static_cast<lv_opa_t>(v), 0);
    });
    lv_anim_set_completed_cb(&ao, [](lv_anim_t *a) {
        if (auto *o = static_cast<lv_obj_t *>(a->var)) {
            lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
        }
    });
    lv_anim_start(&ao);
}

void ScreenWoodfish::strike()
{
    ++count_;
    ++unsaved_taps_;
    update_count_label();
    spawn_float_text();
    play_knock_sound();
    if (unsaved_taps_ >= 10) {
        persist_count_if_dirty();
    }

    /* Tactile strike bounce on mallet & fish body */
    if (mallet_wrap_) {
        lv_anim_delete(mallet_wrap_, nullptr);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, mallet_wrap_);
        lv_anim_set_values(&a, 8, 30);
        lv_anim_set_time(&a, 65);
        lv_anim_set_playback_time(&a, 125);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&a, [](void *obj, int32_t v) {
            lv_obj_set_y(static_cast<lv_obj_t *>(obj), v);
        });
        lv_anim_start(&a);
    }
    if (fish_body_) {
        lv_anim_delete(fish_body_, nullptr);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, fish_body_);
        lv_anim_set_values(&a, 40, 47);
        lv_anim_set_time(&a, 65);
        lv_anim_set_playback_time(&a, 125);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&a, [](void *obj, int32_t v) {
            lv_obj_set_y(static_cast<lv_obj_t *>(obj), v);
        });
        lv_anim_start(&a);
    }
}

bool ScreenWoodfish::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (!root_) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (applied_theme_ != static_cast<uint32_t>(watch_ui::current_theme_id())) {
        apply_theme_styles();
    }
    update_count_label();
    update_sound_btn();
    lv_screen_load(root_);

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
        }), false, "Failed to activate LVGL display source");
    return true;
}

bool ScreenWoodfish::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    s_knock_abort.store(true, std::memory_order_release);
    s_knock_pending.store(0, std::memory_order_release);
    close_clear_modal();
    persist_count_if_dirty();
    if (init_screen_) {
        lv_screen_load(init_screen_);
    }
    return true;
}
