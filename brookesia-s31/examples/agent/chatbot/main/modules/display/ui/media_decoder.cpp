#include "modules/audio/media_focus.hpp"
/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "media_decoder.hpp"
#include "modules/ai_agents.hpp"
#include "modules/audio/voice_frontend.hpp"
#include "private/detached_task.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <strings.h>
#include <sys/stat.h>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/jpeg_decode.h"
#include "esp_jpeg_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_extractor.h"
#include "esp_mp4_extractor.h"
#include "esp_h264_dec.h"
#include "esp_h264_dec_sw.h"
#include "esp_h264_enc_single.h"
#include "esp_h264_enc_single_sw.h"
#include "esp_muxer.h"
#include "mp4_muxer.h"
#include "decoder/impl/esp_aac_dec.h"
#include "encoder/impl/esp_aac_enc.h"

#include "brookesia/hal_adaptor/audio/device.hpp"
#include "brookesia/hal_interface.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/general_services.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/media_resample.hpp"
#include "modules/media/music_session.hpp"

namespace media_decoder {

namespace {

constexpr const char *TAG = "MediaDec";
constexpr int kDecodeTempMax = 360;
constexpr size_t kMaxMp4FrameBytes = 256 * 1024;
constexpr size_t kMuxerIoBufBytes = 32 * 1024;

std::once_flag s_mp4_muxer_reg_once;
std::once_flag s_mp4_extractor_reg_once;

void ensure_mp4_muxer_registered()
{
    std::call_once(s_mp4_muxer_reg_once, [] {
        (void)mp4_muxer_register();
    });
}

void ensure_mp4_extractor_registered()
{
    std::call_once(s_mp4_extractor_reg_once, [] {
        (void)esp_mp4_extractor_register();
    });
}

bool has_ext_ci(const char *name, const char *ext)
{
    if (!name || !ext) return false;
    const size_t nlen = std::strlen(name);
    const size_t elen = std::strlen(ext);
    return nlen > elen && strcasecmp(name + nlen - elen, ext) == 0;
}

inline uint8_t clamp_u8(int v)
{
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

inline uint16_t pack_rgb565(int r, int g, int b)
{
    const uint16_t rr = static_cast<uint16_t>(clamp_u8(r) >> 3);
    const uint16_t gg = static_cast<uint16_t>(clamp_u8(g) >> 2);
    const uint16_t bb = static_cast<uint16_t>(clamp_u8(b) >> 3);
    return static_cast<uint16_t>((rr << 11) | (gg << 5) | bb);
}

inline uint16_t hex_to_rgb565(uint32_t hex)
{
    const uint16_t r = static_cast<uint16_t>((hex >> 19) & 0x1F);
    const uint16_t g = static_cast<uint16_t>((hex >> 10) & 0x3F);
    const uint16_t b = static_cast<uint16_t>((hex >> 3) & 0x1F);
    return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

void round_rect_corners_rgb565(uint16_t *img, int w, int h, int rad, uint16_t bg565)
{
    if (!img || rad <= 0 || rad * 2 >= std::min(w, h)) return;
    const int r2 = rad * rad;
    for (int y = 0; y < rad; ++y) {
        const int dy = rad - y;
        const int dy2 = dy * dy;
        uint16_t *top = img + y * w;
        uint16_t *bot = img + (h - 1 - y) * w;
        for (int x = 0; x < rad; ++x) {
            const int dx = rad - x;
            if (dx * dx + dy2 > r2) {
                top[x] = bg565;
                top[w - 1 - x] = bg565;
                bot[x] = bg565;
                bot[w - 1 - x] = bg565;
            }
        }
    }
}

void round_corners_rgb565(uint16_t *img, int size, int rad, uint16_t bg565)
{
    round_rect_corners_rgb565(img, size, size, rad, bg565);
}

void crop_resize_square_rgb565(const uint16_t *src, int src_w, int src_h,
                               uint16_t *dst, int dst_size)
{
    const int crop = std::min(src_w, src_h);
    const int x0 = (src_w - crop) / 2;
    const int y0 = (src_h - crop) / 2;

    for (int dy = 0; dy < dst_size; ++dy) {
        const int sy = y0 + (dy * crop) / dst_size;
        const int sy2 = std::min(src_h - 1, sy + 1);
        const uint16_t *row0 = src + sy * src_w;
        const uint16_t *row1 = src + sy2 * src_w;
        uint16_t *out = dst + dy * dst_size;

        for (int dx = 0; dx < dst_size; ++dx) {
            const int sx = x0 + (dx * crop) / dst_size;
            const int sx2 = std::min(src_w - 1, sx + 1);
            const uint16_t p00 = row0[sx];
            const uint16_t p01 = row0[sx2];
            const uint16_t p10 = row1[sx];
            const uint16_t p11 = row1[sx2];

            const uint32_t r = ((p00 >> 11) & 0x1F) + ((p01 >> 11) & 0x1F) +
                               ((p10 >> 11) & 0x1F) + ((p11 >> 11) & 0x1F);
            const uint32_t g = ((p00 >> 5) & 0x3F) + ((p01 >> 5) & 0x3F) +
                               ((p10 >> 5) & 0x3F) + ((p11 >> 5) & 0x3F);
            const uint32_t b = (p00 & 0x1F) + (p01 & 0x1F) + (p10 & 0x1F) + (p11 & 0x1F);
            out[dx] = static_cast<uint16_t>(((r >> 2) << 11) | ((g >> 2) << 5) | (b >> 2));
        }
    }
}

esp_err_t mjpeg_dimensions(const uint8_t *data, size_t bytes, int &w, int &h)
{
    jpeg_decode_picture_info_t hw{};
    if (jpeg_decoder_get_info(data, bytes, &hw) == ESP_OK) {
        w = hw.width;
        h = hw.height;
    } else {
        // Keep the same software fallback as hw_jpeg for headers rejected by the hardware probe.
        jpeg_dec_config_t cfg{};
        cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        cfg.rotate = JPEG_ROTATE_0D;
        jpeg_dec_handle_t dec = nullptr;
        auto err = jpeg_dec_open(&cfg, &dec);
        if (err != JPEG_ERR_OK) return err == JPEG_ERR_NO_MEM ? ESP_ERR_NO_MEM : ESP_FAIL;
        jpeg_dec_io_t io{};
        io.inbuf = const_cast<uint8_t *>(data);
        io.inbuf_len = io.inbuf_remain = static_cast<int>(bytes);
        jpeg_dec_header_info_t sw{};
        err = jpeg_dec_parse_header(dec, &io, &sw);
        jpeg_dec_close(dec);
        if (err != JPEG_ERR_OK) return err == JPEG_ERR_NO_MEM ? ESP_ERR_NO_MEM : ESP_FAIL;
        w = sw.width;
        h = sw.height;
    }
    return w > 0 && h > 0 && w <= 2560 && h <= 1920 ? ESP_OK : ESP_FAIL;
}

struct MjpegSurface {
    std::unique_ptr<uint16_t, decltype(&heap_caps_free)> pixels{nullptr, heap_caps_free};
    int source_w = 0, source_h = 0;
    int max_w = 0, max_h = 0;
    int w = 0, h = 0;

    esp_err_t decode(const uint8_t *data, size_t bytes)
    {
        w = h = 0;
        if (!data || !bytes) return ESP_FAIL;
        const bool first = !pixels;
        if (first) {
            const auto err = mjpeg_dimensions(data, bytes, source_w, source_h);
            if (err != ESP_OK) return err;
            max_w = std::min(source_w, 1280);
            max_h = std::min(source_h, 960);
            // A smaller destination still needs a full-size scratch image in hw_jpeg.
            const size_t cap = (static_cast<size_t>(max_w) * max_h * sizeof(uint16_t) + 63) & ~size_t(63);
            pixels.reset(static_cast<uint16_t *>(heap_caps_aligned_alloc(64, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
            if (!pixels) return ESP_ERR_NO_MEM;
        }
        if (hw_jpeg::decode_to_rgb565_ex(data, bytes, pixels.get(), max_w, max_h, &w, &h, true) && w > 0 && h > 0)
            return ESP_OK;
        // A damaged initial frame must not determine the size of all later frames.
        if (first) pixels.reset();
        w = h = 0;
        return ESP_FAIL;
    }
};

void resize_rgb565_viewport(const uint16_t *src, int src_w, int src_h, uint16_t *dst, const Viewport &vp,
                            bool round_corners)
{
    if (!src || !dst || src_w <= 0 || src_h <= 0 || vp.dst_w <= 0 || vp.dst_h <= 0) return;
    const int cw = vp.crop_w > 0 ? vp.crop_w : src_w;
    const int ch = vp.crop_h > 0 ? vp.crop_h : src_h;
    if (vp.crop_x == 0 && vp.crop_y == 0 && cw == src_w && ch == src_h && vp.dst_w == src_w && vp.dst_h == src_h) {
        std::memcpy(dst, src, static_cast<size_t>(vp.dst_w) * vp.dst_h * sizeof(uint16_t));
    } else {
        if (vp.crop_x < 0 || vp.crop_y < 0 || cw > src_w - vp.crop_x || ch > src_h - vp.crop_y) return;
        media_resample::video(src + vp.crop_y * src_w + vp.crop_x, src_w, cw, ch, dst, vp.dst_w, vp.dst_h);
    }
    if (round_corners && vp.dst_w < 350 && vp.dst_h < 350) {
        round_rect_corners_rgb565(dst, vp.dst_w, vp.dst_h, 10, 0x0000);
    }
}

constexpr int kYuvClipBias = 280;
constexpr int kYuvClipSize = 832;

struct FastI420Luts {
    int16_t y_tab[256];
    int16_t vr_tab[256];
    int16_t ug_tab[256];
    int16_t vg_tab[256];
    int16_t ub_tab[256];
    uint16_t clip_r5[kYuvClipSize];
    uint16_t clip_g6[kYuvClipSize];
    uint16_t clip_b5[kYuvClipSize];
    uint16_t circle_x0[kRoundScreenSize];
    uint16_t circle_x1[kRoundScreenSize];
};

FastI420Luts *get_i420_luts()
{
    static FastI420Luts *s_luts = nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        auto *l = static_cast<FastI420Luts *>(heap_caps_aligned_alloc(
            64, (sizeof(FastI420Luts) + 63) & ~size_t(63), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!l) return;
        for (int i = 0; i < 256; ++i) {
            const int c = i > 16 ? (i - 16) : 0;
            l->y_tab[i] = static_cast<int16_t>(((298 * c + 128) >> 8) + kYuvClipBias);
            const int d = i - 128;
            l->vr_tab[i] = static_cast<int16_t>((409 * d) >> 8);
            l->ug_tab[i] = static_cast<int16_t>((-100 * d) >> 8);
            l->vg_tab[i] = static_cast<int16_t>((-208 * d) >> 8);
            l->ub_tab[i] = static_cast<int16_t>((516 * d) >> 8);
        }
        for (int i = 0; i < kYuvClipSize; ++i) {
            int v = i - kYuvClipBias;
            if (v < 0) v = 0;
            else if (v > 255) v = 255;
            l->clip_r5[i] = static_cast<uint16_t>((v & 0xF8) << 8);
            l->clip_g6[i] = static_cast<uint16_t>((v & 0xFC) << 3);
            l->clip_b5[i] = static_cast<uint16_t>(v >> 3);
        }
        constexpr int kC = kRoundScreenSize / 2;
        constexpr int kR = kC + 2;
        constexpr int kR2 = kR * kR;
        for (int y = 0; y < kRoundScreenSize; ++y) {
            const int dy = y - kC;
            const int rem = kR2 - dy * dy;
            if (rem <= 0) {
                l->circle_x0[y] = kC;
                l->circle_x1[y] = kC;
            } else {
                const int half = static_cast<int>(std::sqrt(static_cast<double>(rem))) + 1;
                l->circle_x0[y] = static_cast<uint16_t>(std::max(0, kC - half));
                l->circle_x1[y] = static_cast<uint16_t>(std::min(kRoundScreenSize, kC + half));
            }
        }
        s_luts = l;
    });
    return s_luts;
}

void convert_i420_to_rgb565_viewport(const uint8_t *i420, int src_w, int src_h, uint16_t *dst, const Viewport &vp,
                                     bool round_corners)
{
    if (!i420 || !dst || src_w <= 0 || src_h <= 0 || vp.dst_w <= 0 || vp.dst_h <= 0) return;
    const int cw = vp.crop_w > 0 ? vp.crop_w : src_w;
    const int ch = vp.crop_h > 0 ? vp.crop_h : src_h;
    const int uv_w = src_w >> 1;
    const int uv_h = src_h >> 1;
    const uint8_t *y_plane = i420;
    const uint8_t *u_plane = y_plane + src_w * src_h;
    const uint8_t *v_plane = u_plane + uv_w * uv_h;

    if (cw < 2 || ch < 2 || vp.crop_x < 0 || vp.crop_y < 0 || cw > src_w - vp.crop_x || ch > src_h - vp.crop_y ||
        vp.dst_w > kRoundScreenSize || vp.dst_h > kRoundScreenSize)
        return;
    // Precompute the horizontal taps once per frame. The I420 chroma planes are
    // half resolution. Sample them at the same centre as the filtered luma.
    media_resample::Tap columns[kRoundScreenSize];
    uint16_t line[kRoundScreenSize];
    for (int x = 0; x < vp.dst_w; ++x) columns[x] = media_resample::tap(x, vp.dst_w, vp.crop_x, cw);
    const FastI420Luts *luts = get_i420_luts();
    const bool circle = luts && vp.dst_w == kRoundScreenSize && vp.dst_h == kRoundScreenSize;
    for (int dy = 0; dy < vp.dst_h; ++dy) {
        const auto row = media_resample::tap(dy, vp.dst_h, vp.crop_y, ch);
        const auto *above = y_plane + row.first * src_w;
        const int uv_off = (row.nearest() >> 1) * uv_w;
        const auto *u_row = u_plane + uv_off;
        const auto *v_row = v_plane + uv_off;
        const int x0 = circle ? luts->circle_x0[dy] : 0;
        const int x1 = circle ? luts->circle_x1[dy] : vp.dst_w;
        if (circle) {
            std::fill(line, line + x0, 0);
            std::fill(line + x1, line + vp.dst_w, 0);
        }
        for (int dx = x0; dx < x1; ++dx) {
            const auto col = columns[dx];
            const int y = media_resample::luma(above, above + src_w, col, row.frac);
            const int uv = col.nearest() >> 1;
            const int u = u_row[uv], v = v_row[uv];
            if (luts) {
                const int yv = luts->y_tab[y];
                line[dx] = luts->clip_r5[yv + luts->vr_tab[v]] |
                           luts->clip_g6[yv + luts->ug_tab[u] + luts->vg_tab[v]] |
                           luts->clip_b5[yv + luts->ub_tab[u]];
            } else {
                const int c = 298 * std::max(0, y - 16) + 128;
                line[dx] = pack_rgb565((c + 409 * (v - 128)) >> 8, (c - 100 * (u - 128) - 208 * (v - 128)) >> 8,
                                       (c + 516 * (u - 128)) >> 8);
            }
        }
        std::memcpy(dst + dy * vp.dst_w, line, vp.dst_w * sizeof(*line));
    }

    if (round_corners && vp.dst_w < 350 && vp.dst_h < 350) {
        round_rect_corners_rgb565(dst, vp.dst_w, vp.dst_h, 10, 0x0000);
    }
}

// Detached decoders can overlap while switching clips. Restore only a suspension
// actually acquired by video, and only after the last decoder and call have left.
std::mutex video_boost_mutex;
unsigned video_boost_users = 0;
bool video_agent_suspended = false;

bool video_output_blocked()
{
    return watch_audio::playback_focus.video_blocked() || watch_intercom::foreground_call();
}

class ScopedVideoPerfBoost {
public:
    ScopedVideoPerfBoost()
    {
        using Agent = esp_brookesia::service::helper::AgentManager;
        std::lock_guard lock(video_boost_mutex);
        ++video_boost_users;
        if (video_agent_suspended || watch_intercom::busy() || !Agent::is_running()) return;
        std::unique_lock voice(watch_audio::voice_session_mutex, std::try_to_lock);
        if (!voice.owns_lock() || watch_intercom::busy()) return;
        const auto st = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
        if (st && !*st) {
            (void)Agent::call_function_sync(Agent::FunctionId::Suspend);
            const auto after = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
            if (after && *after) {
                video_agent_suspended = true;
                ESP_LOGI(TAG, "Video playback boosted: suspended background XiaoZhi AFE");
            }
        }
    }

    ~ScopedVideoPerfBoost()
    {
        {
            std::lock_guard lock(video_boost_mutex);
            if (--video_boost_users) return;
        }
        restore_video_agent_if_idle();
    }
};

/* Run a callable strictly on Core 1 (ESP32-S31 PIE SIMD instructions only exist on Core 1). */
template <typename Fn>
bool run_on_core1(Fn &&fn, uint32_t stack_bytes = 24576)
{
#if CONFIG_ESP_H264_S31_USE_ASM
    if (xPortGetCoreID() == 1) {
        return fn();
    }
    struct Trampoline {
        Fn *func;
        SemaphoreHandle_t done;
        bool ok = false;
    } state{&fn, xSemaphoreCreateBinary(), false};
    if (!state.done) return false;
    TaskHandle_t worker = nullptr;
    BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        [](void *arg) {
            auto *st = static_cast<Trampoline *>(arg);
            st->ok = (*(st->func))();
            xSemaphoreGive(st->done);
            vTaskSuspend(nullptr);
        },
        "h264_c1", stack_bytes, &state, 5, &worker, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (created == pdPASS) {
        xSemaphoreTake(state.done, portMAX_DELAY);
        // The semaphore can wake Core 0 while Core 1 is still returning from give().
        while (eTaskGetState(worker) != eSuspended) vTaskDelay(1);
        vTaskDeleteWithCaps(worker);
    }
    vSemaphoreDelete(state.done);
    return state.ok;
#else
    (void)stack_bytes;
    return fn();
#endif
}

/* Detect Annex-B start code (00 00 01 or 00 00 00 01). */
bool has_annexb_start_code(const uint8_t *buf, size_t len)
{
    if (!buf || len < 4) return false;
    if (buf[0] == 0 && buf[1] == 0 && buf[2] == 1) return true;
    return buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 1;
}

/* Convert AVCC (avcC config record) or Annex-B spec_info into Annex-B SPS/PPS bytes. */
void parse_h264_spec_to_annexb(const uint8_t *spec, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    if (!spec || len < 4) return;
    if (has_annexb_start_code(spec, len)) {
        out.assign(spec, spec + len);
        return;
    }
    // ISO 14496-15 AVCDecoderConfigurationRecord starts with configurationVersion == 1.
    if (spec[0] == 1 && len >= 7) {
        size_t pos = 5;
        const int num_sps = spec[pos++] & 0x1F;
        for (int i = 0; i < num_sps && pos + 2 <= len; ++i) {
            const uint16_t nlen = static_cast<uint16_t>((spec[pos] << 8) | spec[pos + 1]);
            pos += 2;
            if (pos + nlen > len) return;
            out.insert(out.end(), {0, 0, 0, 1});
            out.insert(out.end(), spec + pos, spec + pos + nlen);
            pos += nlen;
        }
        if (pos < len) {
            const int num_pps = spec[pos++];
            for (int i = 0; i < num_pps && pos + 2 <= len; ++i) {
                const uint16_t nlen = static_cast<uint16_t>((spec[pos] << 8) | spec[pos + 1]);
                pos += 2;
                if (pos + nlen > len) return;
                out.insert(out.end(), {0, 0, 0, 1});
                out.insert(out.end(), spec + pos, spec + pos + nlen);
                pos += nlen;
            }
        }
    }
}

/* Normalize an MP4 H.264 sample (either Annex-B or 4-byte AVCC length-prefixed) to Annex-B. */
bool normalize_h264_sample_to_annexb(const uint8_t *src, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    if (!src || len < 4) return false;
    if (has_annexb_start_code(src, len)) {
        out.assign(src, src + len);
        return true;
    }
    // Validate 4-byte big-endian AVCC NALU framing before converting.
    size_t pos = 0;
    while (pos + 4 <= len) {
        const uint32_t nlen = (static_cast<uint32_t>(src[pos]) << 24) |
                              (static_cast<uint32_t>(src[pos + 1]) << 16) |
                              (static_cast<uint32_t>(src[pos + 2]) << 8) |
                              static_cast<uint32_t>(src[pos + 3]);
        pos += 4;
        if (nlen == 0 || nlen > len - pos) {
            out.clear();
            return false;
        }
        out.insert(out.end(), {0, 0, 0, 1});
        out.insert(out.end(), src + pos, src + pos + nlen);
        pos += nlen;
    }
    return !out.empty() && pos == len;
}

/* Feed an Annex-B H.264 buffer to TinyH264; returns true when a decoded I420 frame is produced. */
bool feed_h264_decoder(esp_h264_dec_handle_t dec, uint8_t *buf, uint32_t len,
                       uint32_t pts, esp_h264_dec_out_frame_t &last_pic)
{
    last_pic = {};
    esp_h264_dec_in_frame_t in{};
    in.raw_data.buffer = buf;
    in.raw_data.len = len;
    in.pts = pts;
    in.dts = pts;

    while (in.raw_data.len > 0) {
        in.consume = 0;
        esp_h264_dec_out_frame_t out{};
        const esp_h264_err_t err = esp_h264_dec_process(dec, &in, &out);
        if (err != ESP_H264_ERR_OK) {
            break;
        }
        if (out.outbuf != nullptr && out.out_size > 0) {
            // The next process() invalidates outbuf, even for a trailing non-picture NAL.
            last_pic = out;
            return true;
        }
        if (in.consume == 0 || in.consume > in.raw_data.len) {
            break;
        }
        in.raw_data.buffer += in.consume;
        in.raw_data.len -= in.consume;
    }
    return false;
}

bool complete_i420_picture(const esp_h264_dec_out_frame_t &pic, const esp_h264_resolution_t &res)
{
    return res.width && res.height && !((res.width | res.height) & 1) &&
           static_cast<uint64_t>(res.width) * res.height * 3 / 2 <= pic.out_size;
}

/* Extract Annex-B SPS + PPS NALUs from an OpenH264 IDR frame for esp_muxer MP4 stsd/avcC. */
bool extract_sps_pps_annexb(const uint8_t *data, size_t len, std::vector<uint8_t> &out)
{
    out.clear();
    if (!data || len < 5) return false;
    auto find_sc = [&](size_t from, size_t &sc_len) -> size_t {
        for (size_t i = from; i + 3 < len; ++i) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) { sc_len = 3; return i; }
                if (i + 4 < len && data[i + 2] == 0 && data[i + 3] == 1) { sc_len = 4; return i; }
            }
        }
        return len;
    };
    bool has_sps = false;
    bool has_pps = false;
    size_t sc_len = 0;
    size_t pos = find_sc(0, sc_len);
    while (pos < len) {
        const size_t nal_start = pos + sc_len;
        size_t next_sc_len = 0;
        const size_t next_pos = find_sc(nal_start, next_sc_len);
        if (nal_start < next_pos) {
            const uint8_t nal_type = data[nal_start] & 0x1F;
            if (nal_type == 7 || nal_type == 8) {
                out.insert(out.end(), {0, 0, 0, 1});
                out.insert(out.end(), data + nal_start, data + next_pos);
                if (nal_type == 7) has_sps = true;
                if (nal_type == 8) has_pps = true;
            }
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }
    return has_sps && has_pps;
}

struct ExtractorFileCtx {
    FILE *fp = nullptr;
    uint32_t file_size = 0;
    uint8_t *io_buf = nullptr;
};

int ext_file_read(void *buffer, uint32_t size, void *ctx)
{
    auto *fc = static_cast<ExtractorFileCtx *>(ctx);
    if (!fc || !fc->fp) return -1;
    return static_cast<int>(std::fread(buffer, 1, size, fc->fp));
}

int ext_file_seek(uint32_t position, void *ctx)
{
    auto *fc = static_cast<ExtractorFileCtx *>(ctx);
    if (!fc || !fc->fp) return -1;
    return std::fseek(fc->fp, static_cast<long>(position), SEEK_SET) == 0 ? 0 : -1;
}

uint32_t ext_file_size(void *ctx)
{
    auto *fc = static_cast<ExtractorFileCtx *>(ctx);
    return fc ? fc->file_size : 0;
}

struct MuxerFileHandle {
    FILE *fp = nullptr;
    uint8_t *io_buf = nullptr;
};

void *mux_on_open(char *path)
{
    auto *h = new (std::nothrow) MuxerFileHandle{};
    if (!h) return nullptr;
    h->fp = std::fopen(path, "wb+");
    if (!h->fp) {
        delete h;
        return nullptr;
    }
    h->io_buf = storage::allocate_sd_io_buffer(kMuxerIoBufBytes);
    if (h->io_buf) {
        std::setvbuf(h->fp, reinterpret_cast<char *>(h->io_buf), _IOFBF, kMuxerIoBufBytes);
    }
    return h;
}

int mux_on_write(void *writer, void *buffer, int len)
{
    auto *h = static_cast<MuxerFileHandle *>(writer);
    if (!h || !h->fp || len < 0) return -1;
    return static_cast<int>(std::fwrite(buffer, 1, static_cast<size_t>(len), h->fp));
}

int mux_on_seek(void *writer, uint64_t pos)
{
    auto *h = static_cast<MuxerFileHandle *>(writer);
    if (!h || !h->fp) return -1;
    if (pos > 256ULL * 1024ULL * 1024ULL) {
        ESP_LOGE(TAG, "Refusing runaway muxer seek to %llu bytes", static_cast<unsigned long long>(pos));
        return -1;
    }
    return std::fseek(h->fp, static_cast<long>(pos), SEEK_SET) == 0 ? 0 : -1;
}

int mux_on_close(void *writer)
{
    auto *h = static_cast<MuxerFileHandle *>(writer);
    if (!h) return 0;
    int rc = 0;
    if (h->fp) {
        rc = std::fclose(h->fp);
        h->fp = nullptr;
    }
    heap_caps_free(h->io_buf);
    delete h;
    return rc;
}

/* Read the first SOI..EOI JPEG frame from an open FILE into caller buffer. */
size_t read_first_jpeg_frame(FILE *f, uint8_t *out, size_t max_bytes)
{
    uint8_t buf[4096];
    size_t bpos = 0, blen = 0;
    size_t size = 0;

    auto next = [&]() -> int {
        if (size >= max_bytes) return EOF;
        if (bpos == blen) {
            blen = fread(buf, 1, sizeof(buf), f);
            bpos = 0;
            if (blen == 0) return EOF;
        }
        const int c = buf[bpos++];
        out[size++] = static_cast<uint8_t>(c);
        return c;
    };

    if (next() != 0xFF || next() != 0xD8) return 0;

    bool entropy = false;
    for (;;) {
        int marker = next();
        if (marker == EOF) return 0;
        if (marker != 0xFF) {
            if (!entropy) return 0;
            continue;
        }
        do {
            marker = next();
        } while (marker == 0xFF);
        if (marker == EOF || marker == 0xD8) return 0;
        if (marker == 0xD9) return size;
        if (entropy && (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD7))) continue;
        const int hi = next();
        const int lo = next();
        if (hi == EOF || lo == EOF) return 0;
        const int length = (hi << 8) | lo;
        if (length < 2) return 0;
        for (int i = 2; i < length; ++i) {
            if (next() == EOF) return 0;
        }
        entropy = (marker == 0xDA);
    }
}

bool decode_mp4_first_frame_on_core1(const char *path, uint16_t *dst_rgb565,
                                     int max_w, int max_h, int *out_w, int *out_h,
                                     int *duration_sec)
{
    ensure_mp4_extractor_registered();
    struct stat st{};
    if (!path || stat(path, &st) != 0 || st.st_size <= 0) return false;

    ExtractorFileCtx fctx{};
    fctx.fp = std::fopen(path, "rb");
    if (!fctx.fp) return false;
    fctx.file_size = static_cast<uint32_t>(st.st_size);
    fctx.io_buf = storage::allocate_sd_io_buffer(16 * 1024);
    if (fctx.io_buf) {
        std::setvbuf(fctx.fp, reinterpret_cast<char *>(fctx.io_buf), _IOFBF, 16 * 1024);
    }

    esp_extractor_config_t cfg{};
    cfg.type = ESP_EXTRACTOR_TYPE_MP4;
    cfg.extract_mask = ESP_EXTRACT_MASK_VIDEO;
    cfg.in_read_cb = ext_file_read;
    cfg.in_seek_cb = ext_file_seek;
    cfg.in_size_cb = ext_file_size;
    cfg.in_ctx = &fctx;
    cfg.out_pool_size = kMaxMp4FrameBytes;
    cfg.out_align = 64;

    esp_extractor_handle_t ext = nullptr;
    bool ok = false;
    if (esp_extractor_open(&cfg, &ext) == ESP_EXTRACTOR_ERR_OK && ext) {
        if (esp_extractor_parse_stream(ext) == ESP_EXTRACTOR_ERR_OK) {
            uint16_t vnum = 0;
            if (esp_extractor_get_stream_num(ext, ESP_EXTRACTOR_STREAM_TYPE_VIDEO, &vnum) == ESP_EXTRACTOR_ERR_OK && vnum > 0) {
                esp_extractor_stream_info_t vinfo{};
                if (esp_extractor_get_stream_info(ext, ESP_EXTRACTOR_STREAM_TYPE_VIDEO, 0, &vinfo) == ESP_EXTRACTOR_ERR_OK) {
                    if (duration_sec && vinfo.duration > 0) {
                        *duration_sec = std::max(1, static_cast<int>((vinfo.duration + 500) / 1000));
                    }
                    if (vinfo.video_info.format == ESP_EXTRACTOR_VIDEO_FORMAT_MJPEG) {
                        esp_extractor_frame_info_t f{};
                        if (esp_extractor_read_frame(ext, &f) == ESP_EXTRACTOR_ERR_OK && f.frame_buffer && f.frame_size > 0) {
                            ok = hw_jpeg::decode_to_rgb565(f.frame_buffer, f.frame_size, dst_rgb565, max_w, max_h, out_w, out_h);
                            esp_extractor_release_frame(ext, &f);
                        }
                    } else if (vinfo.video_info.format == ESP_EXTRACTOR_VIDEO_FORMAT_H264) {
                        esp_h264_dec_cfg_sw_t dcfg{};
                        dcfg.pic_type = ESP_H264_RAW_FMT_I420;
                        esp_h264_dec_handle_t dec = nullptr;
                        if (esp_h264_dec_sw_new(&dcfg, &dec) == ESP_H264_ERR_OK && dec &&
                                esp_h264_dec_open(dec) == ESP_H264_ERR_OK) {
                            std::vector<uint8_t> annexb;
                            parse_h264_spec_to_annexb(vinfo.spec_info, vinfo.spec_info_len, annexb);
                            esp_h264_dec_out_frame_t pic{};
                            if (!annexb.empty()) {
                                feed_h264_decoder(dec, annexb.data(), static_cast<uint32_t>(annexb.size()), 0, pic);
                            }
                            for (int tries = 0; tries < 24 && !ok; ++tries) {
                                esp_extractor_frame_info_t f{};
                                const auto rr = esp_extractor_read_frame(ext, &f);
                                if (rr != ESP_EXTRACTOR_ERR_OK) break;
                                if (f.stream_type == ESP_EXTRACTOR_STREAM_TYPE_VIDEO && f.frame_buffer && f.frame_size > 0) {
                                    if (normalize_h264_sample_to_annexb(f.frame_buffer, f.frame_size, annexb) &&
                                            feed_h264_decoder(dec, annexb.data(), static_cast<uint32_t>(annexb.size()), f.pts, pic)) {
                                        esp_h264_dec_param_sw_handle_t param = nullptr;
                                        esp_h264_resolution_t res{};
                                        if (esp_h264_dec_sw_get_param_hd(dec, &param) == ESP_H264_ERR_OK &&
                                                esp_h264_dec_get_resolution(param, &res) == ESP_H264_ERR_OK &&
                                                complete_i420_picture(pic, res)) {
                                            const float sx = static_cast<float>(max_w) / res.width;
                                            const float sy = static_cast<float>(max_h) / res.height;
                                            const float sc = std::min(1.0f, std::min(sx, sy));
                                            Viewport vp{};
                                            vp.dst_w = std::clamp(static_cast<int>(res.width * sc) & ~1, 16, max_w);
                                            vp.dst_h = std::clamp(static_cast<int>(res.height * sc) & ~1, 16, max_h);
                                            vp.crop_w = res.width;
                                            vp.crop_h = res.height;
                                            convert_i420_to_rgb565_viewport(pic.outbuf, res.width, res.height, dst_rgb565, vp, false);
                                            if (out_w) *out_w = vp.dst_w;
                                            if (out_h) *out_h = vp.dst_h;
                                            ok = true;
                                        }
                                    }
                                }
                                esp_extractor_release_frame(ext, &f);
                            }
                            esp_h264_dec_close(dec);
                            esp_h264_dec_del(dec);
                        } else if (dec) {
                            esp_h264_dec_del(dec);
                        }
                    }
                }
            }
        }
        esp_extractor_close(ext);
    }

    std::fclose(fctx.fp);
    heap_caps_free(fctx.io_buf);
    return ok;
}

} // namespace

void restore_video_agent_if_idle()
{
    using Agent = esp_brookesia::service::helper::AgentManager;
    std::lock_guard lock(video_boost_mutex);
    if (video_boost_users || !video_agent_suspended || watch_intercom::busy()) return;
    std::lock_guard voice(watch_audio::voice_session_mutex);
    if (watch_intercom::busy()) return;
    if (!Agent::is_running()) {
        video_agent_suspended = false;
        return;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        (void)Agent::call_function_sync(Agent::FunctionId::Resume);
        const auto st = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
        if (st && !*st) {
            video_agent_suspended = false;
            ESP_LOGI(TAG, "Video playback ended: restored background XiaoZhi AFE");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool is_mp4_file(const char *name)
{
    return has_ext_ci(name, ".mp4") || has_ext_ci(name, ".m4v") || has_ext_ci(name, ".mov");
}

bool is_supported_video_file(const char *name)
{
    return is_mp4_file(name) || has_ext_ci(name, ".mjpg") || has_ext_ci(name, ".mjpeg");
}

namespace {

constexpr uint64_t kMp4EpochOffset = 2082844800ULL;

uint64_t read_big_endian(const uint8_t *bytes, size_t count)
{
    uint64_t value = 0;
    for (size_t i = 0; i < count; ++i) value = (value << 8) | bytes[i];
    return value;
}

bool find_mp4_box(FILE *file, long begin, long end, const char *type, long &payload, long &box_end)
{
    while (end - begin >= 8 && std::fseek(file, begin, SEEK_SET) == 0) {
        uint8_t header[8];
        if (std::fread(header, 1, sizeof(header), file) != sizeof(header)) return false;
        uint64_t length = read_big_endian(header, 4);
        long header_size = 8;
        if (length == 1) {
            uint8_t extended[8];
            if (end - begin < 16 || std::fread(extended, 1, sizeof(extended), file) != sizeof(extended)) return false;
            length = read_big_endian(extended, sizeof(extended));
            header_size = 16;
        } else if (length == 0) {
            length = end - begin;
        }
        if (length < static_cast<uint64_t>(header_size) || length > static_cast<uint64_t>(end - begin)) return false;
        box_end = begin + static_cast<long>(length);
        if (std::memcmp(header + 4, type, 4) == 0) {
            payload = begin + header_size;
            return true;
        }
        begin = box_end;
    }
    return false;
}

bool find_mp4_movie(FILE *file, long &start, long &end)
{
    if (std::fseek(file, 0, SEEK_END) != 0) return false;
    const long length = std::ftell(file);
    return length >= 8 && find_mp4_box(file, 0, length, "moov", start, end);
}

size_t seek_mp4_box_times(FILE *file, long payload, long box_end)
{
    if (box_end - payload < 12 || std::fseek(file, payload, SEEK_SET) != 0) return 0;
    const int version = std::fgetc(file);
    const size_t width = version == 0 ? 4 : (version == 1 ? 8 : 0);
    if (width == 0 || box_end - payload < static_cast<long>(4 + 2 * width) ||
        std::fseek(file, 3, SEEK_CUR) != 0) return 0;
    return width;
}

std::time_t read_mp4_box_time(FILE *file, long payload, long box_end)
{
    const size_t width = seek_mp4_box_times(file, payload, box_end);
    uint8_t stamps[16];
    if (!width || std::fread(stamps, width, 2, file) != 2) return 0;
    for (size_t offset = 0; offset < 2 * width; offset += width) {
        const uint64_t raw = read_big_endian(stamps + offset, width);
        if (raw < kMp4EpochOffset || raw - kMp4EpochOffset >= 4102444800ULL) continue;
        const auto timestamp = static_cast<std::time_t>(raw - kMp4EpochOffset);
        if (valid_media_time(timestamp)) return timestamp;
    }
    return 0;
}

} // namespace

std::time_t media_file_time(const char *path, std::time_t modified_at)
{
    if (valid_media_time(modified_at)) return modified_at;
    if (path && is_mp4_file(path)) {
        std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path, "rb"), std::fclose);
        if (file) {
            long movie_start = 0, movie_end = 0, payload = 0, box_end = 0;
            if (find_mp4_movie(file.get(), movie_start, movie_end)) {
                if (find_mp4_box(file.get(), movie_start, movie_end, "mvhd", payload, box_end)) {
                    if (const auto time = read_mp4_box_time(file.get(), payload, box_end)) return time;
                }

                long track_start = 0, track_end = 0;
                for (long next = movie_start;
                        find_mp4_box(file.get(), next, movie_end, "trak", track_start, track_end);
                        next = track_end) {
                    if (find_mp4_box(file.get(), track_start, track_end, "tkhd", payload, box_end)) {
                        if (const auto time = read_mp4_box_time(file.get(), payload, box_end)) return time;
                    }
                    if (find_mp4_box(file.get(), track_start, track_end, "mdia", payload, box_end) &&
                            find_mp4_box(file.get(), payload, box_end, "mdhd", payload, box_end)) {
                        if (const auto time = read_mp4_box_time(file.get(), payload, box_end)) return time;
                    }
                }
            }
        }
    }
    return path ? media_sort::parse_filename_media_time(path) : 0;
}

bool set_mp4_recording_time(const char *path, std::time_t captured_at)
{
    if (!valid_media_time(captured_at)) return false;
    FILE *file = std::fopen(path, "r+b");
    if (!file) return false;
    long start = 0, end = 0, payload = 0, box_end = 0;
    const size_t width = find_mp4_movie(file, start, end) &&
                         find_mp4_box(file, start, end, "mvhd", payload, box_end)
                         ? seek_mp4_box_times(file, payload, box_end) : 0;
    uint64_t stamp = kMp4EpochOffset + static_cast<uint64_t>(captured_at);
    bool written = false;
    if (width == 8 || (width == 4 && stamp <= UINT32_MAX)) {
        uint8_t bytes[16];
        uint64_t v = stamp;
        for (size_t i = width; i > 0; --i) {
            bytes[i - 1] = static_cast<uint8_t>(v);
            v >>= 8;
        }
        std::memcpy(bytes + width, bytes, width);
        written = std::fwrite(bytes, 1, 2 * width, file) == 2 * width;
    }
    return std::fclose(file) == 0 && written;
}

FitMode resolve_fit_mode(int src_w, int src_h, FitMode mode)
{
    if (mode != FitMode::Auto) return mode;
    if (src_w <= 0 || src_h <= 0) return FitMode::Centered;
    const float ar = static_cast<float>(src_w) / static_cast<float>(src_h);
    // Match Album photo & Camera preview framing:
    //   - Near-square 1:1 recordings fill the 360x360 round glass (FillCircle)
    //   - Wide / portrait videos span full 360 px width/height centered (Centered, zero side gap)
    return (ar >= 0.82f && ar <= 1.22f) ? FitMode::FillCircle : FitMode::Centered;
}

Viewport compute_round_viewport(int src_w, int src_h, FitMode mode)
{
    Viewport vp{};
    if (src_w <= 0 || src_h <= 0) {
        vp.dst_w = 256;
        vp.dst_h = 256;
        return vp;
    }
    const FitMode eff = resolve_fit_mode(src_w, src_h, mode);
    if (eff == FitMode::Centered) {
        // Wide/tall clips match Album photo & Camera preview size (360 px full width/height);
        // 1:1 square clips use a clean 256x256 centered window so all 4 corners stay visible inside the round bezel.
        const float ar = static_cast<float>(src_w) / static_cast<float>(src_h);
        const int extent = (ar >= 0.82f && ar <= 1.22f) ? 256 : kRoundScreenSize;
        const int longest = std::max(src_w, src_h);
        vp.dst_w = std::max(2, (src_w * extent / longest) & ~1);
        vp.dst_h = std::max(2, (src_h * extent / longest) & ~1);
        vp.crop_w = src_w;
        vp.crop_h = src_h;
        return vp;
    }
    if (eff == FitMode::FillCircle) {
        const int crop = std::min(src_w, src_h);
        vp.dst_w = kRoundScreenSize;
        vp.dst_h = kRoundScreenSize;
        vp.crop_x = (src_w - crop) / 2;
        vp.crop_y = (src_h - crop) / 2;
        vp.crop_w = crop;
        vp.crop_h = crop;
        return vp;
    }

    // Exact inscribed axis-aligned rectangle inside circle of radius kRoundSafeRadius (174 px):
    // sqrt((dw/2)^2 + (dh/2)^2) == R => scale = 2*R / hypot(src_w, src_h).
    // Preserves native aspect ratio with zero corner clipping and maximum circular utilization:
    //   16:9 -> 304x170 | 4:3 -> 278x208 | 1:1 -> 246x246 | 9:16 -> 170x304
    const float diag = std::hypotf(static_cast<float>(src_w), static_cast<float>(src_h));
    const float scale = (2.0f * static_cast<float>(kRoundSafeRadius)) / std::max(1.0f, diag);
    int dw = static_cast<int>(std::lround(src_w * scale)) & ~1;
    int dh = static_cast<int>(std::lround(src_h * scale)) & ~1;
    vp.dst_w = std::clamp(dw, 64, 348);
    vp.dst_h = std::clamp(dh, 64, 348);
    vp.crop_x = 0;
    vp.crop_y = 0;
    vp.crop_w = src_w;
    vp.crop_h = src_h;
    return vp;
}

/* ==================== Legacy MjpgStream ==================== */

MjpgStream::MjpgStream(std::string filename) : path(std::move(filename)) {}

MjpgStream::~MjpgStream()
{
    if (file) {
        fclose(file);
        file = nullptr;
    }
    heap_caps_free(jpeg);
    jpeg = nullptr;
}

bool MjpgStream::open()
{
    if (path.starts_with("/sdcard/")) {
        sd = storage::SdAccess();
        if (!sd) return false;
    }
    struct stat st{};
    if (stat(path.c_str(), &st) == 0 && st.st_size > 0) {
        file_size = static_cast<size_t>(st.st_size);
    }
    file = fopen(path.c_str(), "rb");
    if (!file) return false;
    jpeg = static_cast<uint8_t *>(heap_caps_malloc(kMaxJpegFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    return jpeg != nullptr;
}

bool MjpgStream::rewind()
{
    if (!file) return false;
    if (fseek(file, 0, SEEK_SET) != 0) return false;
    read_pos = read_size = 0;
    current_offset = 0;
    frame_index = 0;
    return true;
}

int MjpgStream::read_byte()
{
    if (read_pos == read_size) {
        read_size = fread(block.data(), 1, block.size(), file);
        read_pos = 0;
        if (read_size == 0) return EOF;
    }
    ++current_offset;
    return block[read_pos++];
}

size_t MjpgStream::read_frame(bool loop)
{
    if (!file || !jpeg) return 0;
    size_t size = 0;
    auto next = [&]() -> int {
        if (size == kMaxJpegFrameBytes) return EOF;
        const int c = read_byte();
        if (c != EOF) jpeg[size++] = static_cast<uint8_t>(c);
        return c;
    };

    int first = next();
    if (first == EOF && loop && have_frame && !ferror(file) && rewind()) {
        size = 0;
        first = next();
    }
    if (first != 0xFF || next() != 0xD8) return 0;

    bool entropy = false;
    for (;;) {
        int marker = next();
        if (marker == EOF) return 0;
        if (marker != 0xFF) {
            if (!entropy) return 0;
            continue;
        }
        do {
            marker = next();
        } while (marker == 0xFF);
        if (marker == EOF || marker == 0xD8) return 0;
        if (marker == 0xD9) {
            have_frame = true;
            ++frame_index;
            if (estimated_frames == 0 && size > 0 && file_size > 0) {
                estimated_frames = std::max<uint32_t>(1, static_cast<uint32_t>(file_size / size));
            }
            return size;
        }
        if (entropy && (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD7))) continue;
        const int hi = next();
        const int lo = next();
        if (hi == EOF || lo == EOF) return 0;
        const int length = (hi << 8) | lo;
        if (length < 2) return 0;
        for (int i = 2; i < length; ++i) {
            if (next() == EOF) return 0;
        }
        entropy = (marker == 0xDA);
    }
}

/* ==================== Unified Core-1 VideoPlayer ==================== */

VideoPlayer::VideoPlayer(std::string path)
    : path_(std::move(path)), is_mp4_(is_mp4_file(path_.c_str()))
{
}

VideoPlayer::~VideoPlayer()
{
    stop();
}

bool VideoPlayer::start(FitMode mode, FrameCallback on_frame, ErrorCallback on_error, EndCallback on_end,
                        uint32_t initial_position, bool paused)
{
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    stop_req_.store(false, std::memory_order_release);
    paused_.store(paused, std::memory_order_release);
    seek_request_.store(initial_position || paused ? initial_position : kNoSeek, std::memory_order_release);
    fit_mode_.store(static_cast<uint8_t>(mode), std::memory_order_release);
    on_frame_ = std::move(on_frame);
    on_error_ = std::move(on_error);
    on_end_ = std::move(on_end);

    for (auto &buf : frames_) {
        if (!buf) {
            auto *pixels = static_cast<uint16_t *>(heap_caps_aligned_alloc(
                16, static_cast<size_t>(kRoundScreenSize) * kRoundScreenSize * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
            if (pixels) buf = std::shared_ptr<uint16_t>(pixels, heap_caps_free);
        }
        if (!buf) {
            running_.store(false, std::memory_order_release);
            return false;
        }
    }

    auto *holder = new (std::nothrow) std::shared_ptr<VideoPlayer>(shared_from_this());
    if (!holder) {
        running_.store(false, std::memory_order_release);
        return false;
    }
    // Pin strictly to Core 1 so ESP32-S31 PIE SIMD H.264 assembly executes safely.
    // Give full-screen playback priority 8 (below LVGL 10 / swdraw 9) for smooth 25 FPS pacing.
    const UBaseType_t priority = on_end_ ? 8 : 7;
    watch_audio::decoder_owner(true);
    if (watch_tasks::start_detached(worker_entry, "mp4_play", 32 * 1024, holder, priority, 1) != pdPASS) {
        watch_audio::decoder_owner(false);
        delete holder;
        running_.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void VideoPlayer::stop()
{
    stop_req_.store(true, std::memory_order_release);
}

void VideoPlayer::seek(uint32_t position_ms)
{
    seek_request_.store(position_ms, std::memory_order_release);
}

std::shared_ptr<uint16_t> VideoPlayer::writable_frame()
{
    while (!stop_req_.load(std::memory_order_acquire)) {
        for (const auto &frame : frames_) {
            if (frame.use_count() == 1) return frame;
        }
        vTaskDelay(1);
    }
    return {};
}

void VideoPlayer::set_paused(bool paused)
{
    paused_.store(paused, std::memory_order_release);
}

void VideoPlayer::set_fit_mode(FitMode mode)
{
    fit_mode_.store(static_cast<uint8_t>(mode), std::memory_order_release);
    fit_changed_.store(true, std::memory_order_release);
}

void VideoPlayer::worker_entry(void *arg)
{
    std::unique_ptr<std::shared_ptr<VideoPlayer>> holder(static_cast<std::shared_ptr<VideoPlayer> *>(arg));
    if (!(*holder)->stop_req_.load() && watch_audio::sync_focus()) {
        (*holder)->run_worker();
    } else if (!(*holder)->stop_req_.load() && (*holder)->on_error_) {
        (*holder)->on_error_("音频暂不可用");
    }
    watch_audio::decoder_owner(false);
    (*holder)->running_.store(false, std::memory_order_release);
}

void VideoPlayer::run_worker()
{
    if (is_mp4_) {
        run_mp4_loop();
    } else {
        run_mjpg_loop();
    }
}

namespace {

struct VideoAudioPkt {
    uint8_t *data = nullptr;
    uint32_t len = 0;
    bool reset = false;
};

struct VideoAudioContext {
    QueueHandle_t queue = nullptr;
    esp_brookesia::hal::audio::CodecPlayerIface *player = nullptr;
    esp_brookesia::hal::InterfaceHandle<esp_brookesia::hal::audio::CodecPlayerIface> player_hold;
    std::atomic<bool> stop{false};
    std::atomic<bool> done{false};
    const std::atomic<bool> *paused = nullptr;
    uint32_t format = 0; // ESP_EXTRACTOR_AUDIO_FORMAT_*
    uint32_t sample_rate = 16000;
    uint8_t channels = 1;
    bool player_opened = false;
};

void drain_video_audio_queue(QueueHandle_t q)
{
    if (!q) return;
    VideoAudioPkt pkt{};
    while (xQueueReceive(q, &pkt, 0) == pdTRUE) {
        heap_caps_free(pkt.data);
    }
}

void write_pcm16_to_dac_48k(esp_brookesia::hal::audio::CodecPlayerIface *player,
                            const int16_t *pcm, size_t total_samples,
                            uint32_t src_rate, uint8_t src_ch,
                            int32_t *out_buf, size_t out_cap_frames,
                            int32_t &prev_l, int32_t &prev_r)
{
    if (!player || !pcm || total_samples == 0 || src_rate == 0 || src_ch == 0) return;
    const auto &svc = GeneralServices::get_instance();
    if (video_output_blocked() || svc.is_muted() || svc.user_volume(60) == 0 ||
        watch_alarm::AlarmManager::get_instance().is_ringing()) {
        prev_l = prev_r = 0;
        return;
    }

    const size_t src_frames = total_samples / src_ch;
    if (src_frames == 0) return;

    // Linear resampling from src_rate (e.g. 16k / 24k / 44.1k / 48k) to 48000 Hz stereo 32-bit
    const uint64_t step_q16 = (static_cast<uint64_t>(src_rate) << 16) / 48000ULL;
    const size_t total_out = std::max<size_t>(1, static_cast<size_t>((static_cast<uint64_t>(src_frames) * 48000ULL) / src_rate));
    uint64_t pos_q16 = 0;
    size_t produced = 0;
    player->set_playback_silenced(false);

    while (produced < total_out) {
        const size_t batch = std::min(out_cap_frames, total_out - produced);
        size_t oidx = 0;
        for (size_t i = 0; i < batch; ++i) {
            const size_t idx0 = std::min(src_frames - 1, static_cast<size_t>(pos_q16 >> 16));
            const size_t idx1 = std::min(src_frames - 1, idx0 + 1);
            const int32_t frac = static_cast<int32_t>(pos_q16 & 0xFFFFU);
            int32_t l0 = 0, r0 = 0, l1 = 0, r1 = 0;
            if (src_ch == 1) {
                l0 = r0 = pcm[idx0];
                l1 = r1 = pcm[idx1];
            } else {
                l0 = pcm[idx0 * src_ch];
                r0 = pcm[idx0 * src_ch + 1];
                l1 = pcm[idx1 * src_ch];
                r1 = pcm[idx1 * src_ch + 1];
            }
            // Weights sum to 65536, so even opposite full-scale samples fit int32_t.
            const int32_t sl = (l0 * (65536 - frac) + l1 * frac) >> 16;
            const int32_t sr = (r0 * (65536 - frac) + r1 * frac) >> 16;
            // Smooth headroom scale to 32-bit I2S slot (matches intercom.cpp)
            out_buf[oidx++] = sl * 49152;
            out_buf[oidx++] = sr * 49152;
            prev_l = sl;
            prev_r = sr;
            pos_q16 += step_q16;
        }
        if (video_output_blocked()) return;
        (void)player->write_data(reinterpret_cast<const uint8_t *>(out_buf), oidx * sizeof(int32_t));
        produced += batch;
    }
}

void video_audio_worker(void *arg)
{
    auto *ctx = static_cast<VideoAudioContext *>(arg);
    void *aac_dec = nullptr;
    bool aac_inited = false;
    uint32_t cur_rate = ctx->sample_rate ? ctx->sample_rate : 16000;
    uint8_t cur_ch = ctx->channels ? ctx->channels : 1;

    constexpr size_t kPcmOutBytes = 8192;
    constexpr size_t kResampFrames = 1024;
    auto *pcm_buf = static_cast<uint8_t *>(heap_caps_malloc(kPcmOutBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto *dac_buf = static_cast<int32_t *>(heap_caps_malloc(kResampFrames * 2 * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    int32_t prev_l = 0, prev_r = 0;

    while (!ctx->stop.load(std::memory_order_acquire)) {
        if (video_output_blocked() || (ctx->paused && ctx->paused->load(std::memory_order_acquire))) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        VideoAudioPkt pkt{};
        if (xQueueReceive(ctx->queue, &pkt, pdMS_TO_TICKS(30)) != pdTRUE) {
            continue;
        }
        if (pkt.reset) {
            if (aac_dec) esp_aac_dec_reset(aac_dec);
            prev_l = prev_r = 0;
            heap_caps_free(pkt.data);
            continue;
        }
        if (!pkt.data || pkt.len == 0 || !pcm_buf || !dac_buf) {
            heap_caps_free(pkt.data);
            continue;
        }

        if (ctx->format == ESP_EXTRACTOR_AUDIO_FORMAT_PCM) {
            write_pcm16_to_dac_48k(ctx->player, reinterpret_cast<const int16_t *>(pkt.data),
                                   pkt.len / sizeof(int16_t), cur_rate, cur_ch,
                                   dac_buf, kResampFrames, prev_l, prev_r);
        } else if (ctx->format == ESP_EXTRACTOR_AUDIO_FORMAT_AAC) {
            if (!aac_inited) {
                aac_inited = true;
                const bool has_adts = (pkt.len >= 7 && pkt.data[0] == 0xFF && (pkt.data[1] & 0xF0) == 0xF0);
                esp_aac_dec_cfg_t dcfg{};
                dcfg.sample_rate = static_cast<int32_t>(cur_rate);
                dcfg.channel = cur_ch;
                dcfg.bits_per_sample = 16;
                dcfg.no_adts_header = !has_adts;
                dcfg.aac_plus_enable = false;
                if (esp_aac_dec_open(&dcfg, sizeof(dcfg), &aac_dec) != ESP_AUDIO_ERR_OK) {
                    ESP_LOGW(TAG, "esp_aac_dec_open failed (sr=%lu ch=%u adts=%d)",
                             static_cast<unsigned long>(cur_rate), cur_ch, has_adts ? 1 : 0);
                    aac_dec = nullptr;
                }
            }
            if (aac_dec) {
                esp_audio_dec_in_raw_t raw{};
                raw.buffer = pkt.data;
                raw.len = pkt.len;
                int guard = 0;
                while (raw.len > 0 && guard++ < 8 && !ctx->stop.load(std::memory_order_acquire)) {
                    esp_audio_dec_out_frame_t out{};
                    out.buffer = pcm_buf;
                    out.len = kPcmOutBytes;
                    esp_audio_dec_info_t dinfo{};
                    const auto err = esp_aac_dec_decode(aac_dec, &raw, &out, &dinfo);
                    if (err != ESP_AUDIO_ERR_OK) break;
                    if (dinfo.sample_rate > 0) cur_rate = dinfo.sample_rate;
                    if (dinfo.channel > 0) cur_ch = dinfo.channel;
                    if (out.decoded_size > 0) {
                        write_pcm16_to_dac_48k(ctx->player, reinterpret_cast<const int16_t *>(pcm_buf),
                                               out.decoded_size / sizeof(int16_t), cur_rate, cur_ch,
                                               dac_buf, kResampFrames, prev_l, prev_r);
                    }
                    if (raw.consumed == 0 || raw.consumed > raw.len) break;
                    raw.buffer += raw.consumed;
                    raw.len -= raw.consumed;
                }
            }
        }
        heap_caps_free(pkt.data);
    }

    if (aac_dec) esp_aac_dec_close(aac_dec);
    heap_caps_free(pcm_buf);
    heap_caps_free(dac_buf);
    ctx->done.store(true, std::memory_order_release);
    vTaskSuspend(nullptr);
}

} // namespace

void VideoPlayer::run_mp4_loop()
{
    ScopedVideoPerfBoost perf_boost;
    ensure_mp4_extractor_registered();
    const bool on_sd = path_.starts_with("/sdcard/");
    storage::SdAccess sd(on_sd);
    if (on_sd && !sd) {
        if (on_error_) on_error_("SD卡未就绪");
        return;
    }

    struct stat st{};
    if (stat(path_.c_str(), &st) != 0 || st.st_size <= 0) {
        if (on_error_) on_error_("无法打开视频文件");
        return;
    }

    ExtractorFileCtx fctx{};
    fctx.fp = std::fopen(path_.c_str(), "rb");
    if (!fctx.fp) {
        if (on_error_) on_error_("无法打开视频文件");
        return;
    }
    fctx.file_size = static_cast<uint32_t>(st.st_size);
    fctx.io_buf = storage::allocate_sd_io_buffer(32 * 1024);
    if (fctx.io_buf) {
        std::setvbuf(fctx.fp, reinterpret_cast<char *>(fctx.io_buf), _IOFBF, 32 * 1024);
    }

    esp_extractor_config_t cfg{};
    cfg.type = ESP_EXTRACTOR_TYPE_MP4;
    cfg.extract_mask = ESP_EXTRACT_MASK_AV;
    cfg.in_read_cb = ext_file_read;
    cfg.in_seek_cb = ext_file_seek;
    cfg.in_size_cb = ext_file_size;
    cfg.in_ctx = &fctx;
    cfg.out_pool_size = kMaxMp4FrameBytes;
    cfg.out_align = 64;

    esp_extractor_handle_t ext = nullptr;
    const auto open_err = esp_extractor_open(&cfg, &ext);
    const auto parse_err = (open_err == ESP_EXTRACTOR_ERR_OK && ext)
                               ? esp_extractor_parse_stream(ext)
                               : open_err;
    if (open_err != ESP_EXTRACTOR_ERR_OK || !ext || parse_err != ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGW(TAG, "MP4 parse failed (size=%lu, open=%d, parse=%d)",
                 static_cast<unsigned long>(fctx.file_size),
                 static_cast<int>(open_err), static_cast<int>(parse_err));
        if (ext) esp_extractor_close(ext);
        std::fclose(fctx.fp);
        heap_caps_free(fctx.io_buf);
        if (on_error_) {
            on_error_(parse_err == ESP_EXTRACTOR_ERR_WRONG_HEADER || parse_err == ESP_EXTRACTOR_ERR_NOT_FOUND
                          ? "MP4 文件已损坏或缺少索引"
                          : "无法解析 MP4 文件");
        }
        return;
    }

    uint16_t vnum = 0, anum = 0;
    (void)esp_extractor_get_stream_num(ext, ESP_EXTRACTOR_STREAM_TYPE_VIDEO, &vnum);
    (void)esp_extractor_get_stream_num(ext, ESP_EXTRACTOR_STREAM_TYPE_AUDIO, &anum);

    esp_extractor_stream_info_t vinfo{};
    if (vnum == 0 || esp_extractor_get_stream_info(ext, ESP_EXTRACTOR_STREAM_TYPE_VIDEO, 0, &vinfo) != ESP_EXTRACTOR_ERR_OK) {
        esp_extractor_close(ext);
        std::fclose(fctx.fp);
        heap_caps_free(fctx.io_buf);
        if (on_error_) on_error_("MP4 无视频轨");
        return;
    }

    /* Optional built-in synchronized audio playback (AAC-LC / PCM) on Core 0 */
    std::unique_ptr<VideoAudioContext> audio_ctx;
    TaskHandle_t audio_worker = nullptr;
    if (anum > 0) {
        esp_extractor_stream_info_t ainfo{};
        if (esp_extractor_get_stream_info(ext, ESP_EXTRACTOR_STREAM_TYPE_AUDIO, 0, &ainfo) == ESP_EXTRACTOR_ERR_OK &&
                (ainfo.audio_info.format == ESP_EXTRACTOR_AUDIO_FORMAT_AAC ||
                 ainfo.audio_info.format == ESP_EXTRACTOR_AUDIO_FORMAT_PCM)) {
            auto player = esp_brookesia::hal::acquire_first_interface<esp_brookesia::hal::audio::CodecPlayerIface>();
            if (!stop_req_.load(std::memory_order_acquire) && player && player->open({32, 2, 48000})) {
                audio_ctx = std::make_unique<VideoAudioContext>();
                audio_ctx->player_hold = std::move(player);
                audio_ctx->player = audio_ctx->player_hold.operator->();
                audio_ctx->player_opened = true;
                audio_ctx->paused = &paused_;
                audio_ctx->format = ainfo.audio_info.format;
                audio_ctx->sample_rate = ainfo.audio_info.sample_rate ? ainfo.audio_info.sample_rate : 16000;
                audio_ctx->channels = ainfo.audio_info.channel ? ainfo.audio_info.channel : 1;
                // Keep FreeRTOS Queue_t + spinlock in internal SRAM (~400 B temporary during MP4 playback).
                audio_ctx->queue = xQueueCreate(24, sizeof(VideoAudioPkt));
                if (audio_ctx->queue &&
                        xTaskCreatePinnedToCoreWithCaps(video_audio_worker, "vid_aud", 24 * 1024, audio_ctx.get(),
                                                        7, &audio_worker, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
                    has_audio_.store(true, std::memory_order_release);
                    ESP_LOGI(TAG, "MP4 audio ready: fmt=0x%08lx sr=%lu ch=%u",
                             static_cast<unsigned long>(audio_ctx->format),
                             static_cast<unsigned long>(audio_ctx->sample_rate), audio_ctx->channels);
                } else {
                    if (audio_ctx->queue) vQueueDelete(audio_ctx->queue);
                    audio_ctx->player->close();
                    audio_ctx.reset();
                }
            }
        }
    }

    auto shutdown_audio = [&]() {
        if (!audio_ctx) return;
        audio_ctx->stop.store(true, std::memory_order_release);
        if (audio_worker) {
            for (int i = 0; !audio_ctx->done.load(std::memory_order_acquire) ||
                            eTaskGetState(audio_worker) != eSuspended; ++i) {
                if (i == 40) ESP_LOGW(TAG, "Waiting for MP4 audio task to close");
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            vTaskDeleteWithCaps(audio_worker);
            audio_worker = nullptr;
        }
        drain_video_audio_queue(audio_ctx->queue);
        if (audio_ctx->queue) {
            vQueueDelete(audio_ctx->queue);
            audio_ctx->queue = nullptr;
        }
        if (audio_ctx->player_opened && audio_ctx->player) {
            audio_ctx->player->close();
            audio_ctx->player_opened = false;
        }
        audio_ctx.reset();
    };

    const auto vfmt = vinfo.video_info.format;
    const uint32_t dur_ms = vinfo.duration;
    duration_ms_.store(dur_ms, std::memory_order_release);
    src_w_.store(vinfo.video_info.width, std::memory_order_release);
    src_h_.store(vinfo.video_info.height, std::memory_order_release);

    ESP_LOGI(TAG, "MP4 opened (%ux%u, fmt=0x%08lx, dur=%lu ms, fps=%u, audio=%u/%d)",
             vinfo.video_info.width, vinfo.video_info.height,
             static_cast<unsigned long>(vfmt), static_cast<unsigned long>(dur_ms),
             vinfo.video_info.fps, anum, audio_worker ? 1 : 0);

    esp_h264_dec_handle_t h264_dec = nullptr;
    MjpegSurface jpeg;
    std::vector<uint8_t> spec_annexb;
    std::vector<uint8_t> sample_annexb;

    auto init_h264_decoder = [&]() -> bool {
        if (h264_dec) {
            esp_h264_dec_close(h264_dec);
            esp_h264_dec_del(h264_dec);
            h264_dec = nullptr;
        }
        esp_h264_dec_cfg_sw_t dcfg{};
        dcfg.pic_type = ESP_H264_RAW_FMT_I420;
        if (esp_h264_dec_sw_new(&dcfg, &h264_dec) != ESP_H264_ERR_OK || !h264_dec ||
                esp_h264_dec_open(h264_dec) != ESP_H264_ERR_OK) {
            if (h264_dec) {
                esp_h264_dec_del(h264_dec);
                h264_dec = nullptr;
            }
            return false;
        }
        if (!spec_annexb.empty()) {
            esp_h264_dec_out_frame_t dummy{};
            feed_h264_decoder(h264_dec, spec_annexb.data(), static_cast<uint32_t>(spec_annexb.size()), 0, dummy);
        }
        return true;
    };

    if (vfmt == ESP_EXTRACTOR_VIDEO_FORMAT_H264) {
        parse_h264_spec_to_annexb(vinfo.spec_info, vinfo.spec_info_len, spec_annexb);
        if (!init_h264_decoder()) {
            shutdown_audio();
            esp_extractor_close(ext);
            std::fclose(fctx.fp);
            heap_caps_free(fctx.io_buf);
            if (on_error_) on_error_("H.264 解码器初始化失败");
            return;
        }
    } else if (vfmt != ESP_EXTRACTOR_VIDEO_FORMAT_MJPEG) {
        shutdown_audio();
        esp_extractor_close(ext);
        std::fclose(fctx.fp);
        heap_caps_free(fctx.io_buf);
        if (on_error_) on_error_("仅支持 H.264 / MJPEG 格式 MP4");
        return;
    }

    uint32_t frame_index = 0;
    uint32_t first_pts = 0;
    bool have_first_pts = false;
    bool just_looped = false;
    bool reached_end = false;
    uint32_t seek_target = kNoSeek;
    int seek_fallback_stage = 0;
    int64_t clock_base_us = esp_timer_get_time();
    const int64_t play_start_us = clock_base_us;
    const uint32_t fallback_frame_ms = vinfo.video_info.fps > 0
                                           ? std::clamp<uint32_t>(1000U / vinfo.video_info.fps, 33U, 200U)
                                           : 40U;
    uint32_t prev_pts = 0;

    // Cache last decoded frame (I420 or RGB565) in PSRAM so tapping screen to toggle Circle<->Centered
    // re-renders instantaneously even when playback is paused.
    uint8_t *last_raw = nullptr;
    size_t last_raw_cap = 0;
    int last_raw_w = 0, last_raw_h = 0;
    uint32_t last_shown_pts = 0;

    auto emit_cached_fit = [&]() {
        if ((!last_raw && !jpeg.pixels) || last_raw_w <= 0 || last_raw_h <= 0 || !on_frame_) return;
        auto pixels = writable_frame();
        if (!pixels) return;
        const FitMode req_mode = static_cast<FitMode>(fit_mode_.load(std::memory_order_acquire));
        const FitMode eff_mode = resolve_fit_mode(last_raw_w, last_raw_h, req_mode);
        const Viewport vp = compute_round_viewport(last_raw_w, last_raw_h, eff_mode);
        if (last_raw) {
            convert_i420_to_rgb565_viewport(last_raw, last_raw_w, last_raw_h, pixels.get(), vp,
                                             eff_mode == FitMode::AdaptiveCircle);
        } else {
            resize_rgb565_viewport(jpeg.pixels.get(), last_raw_w, last_raw_h,
                                   pixels.get(), vp, eff_mode == FitMode::AdaptiveCircle);
        }
        const int pct = dur_ms > 0
                            ? static_cast<int>(std::min<uint64_t>(100ULL, (static_cast<uint64_t>(last_shown_pts) * 100ULL) / dur_ms))
                            : 0;
        VideoFrameInfo info{};
        info.pixels = std::move(pixels);
        info.width = vp.dst_w;
        info.height = vp.dst_h;
        info.src_width = last_raw_w;
        info.src_height = last_raw_h;
        info.pts_ms = last_shown_pts;
        info.duration_ms = dur_ms;
        info.frame_index = frame_index;
        info.progress_pct = pct;
        info.has_audio = has_audio_.load(std::memory_order_acquire);
        info.effective_fit = eff_mode;
        on_frame_(info);
    };

    while (!stop_req_.load(std::memory_order_acquire)) {
        if (on_sd && !storage::sd_ready()) break;
        if (video_output_blocked()) {
            const auto start = esp_timer_get_time();
            while (video_output_blocked() && !stop_req_.load(std::memory_order_acquire) &&
                   (!on_sd || storage::sd_ready())) vTaskDelay(pdMS_TO_TICKS(20));
            clock_base_us += esp_timer_get_time() - start;
            continue; // preserve the user's pause state and any queued seek
        }
        const uint32_t requested = seek_request_.exchange(kNoSeek, std::memory_order_acq_rel);
        if (requested != kNoSeek) {
            const uint32_t tail_guard = fallback_frame_ms * 2;
            const uint32_t last = dur_ms > tail_guard ? dur_ms - tail_guard : 0;
            const uint32_t target_ms = std::min(requested, last);
            if (esp_extractor_seek(ext, target_ms) != ESP_EXTRACTOR_ERR_OK) {
                ESP_LOGW(TAG, "MP4 seek rejected: %lu", static_cast<unsigned long>(requested));
                if (frame_index == 0 && paused_.load()) seek_target = 0;
            } else {
                if (vfmt == ESP_EXTRACTOR_VIDEO_FORMAT_H264 && !init_h264_decoder()) {
                    if (on_error_) on_error_("无法定位视频");
                    break;
                }
                if (audio_ctx && audio_ctx->queue) {
                    drain_video_audio_queue(audio_ctx->queue);
                    VideoAudioPkt reset{};
                    reset.reset = true;
                    (void)xQueueSend(audio_ctx->queue, &reset, 0);
                }
                seek_target = target_ms;
                seek_fallback_stage = 0;
                have_first_pts = false;
                prev_pts = 0;
            }
        }
        if (seek_target == kNoSeek && paused_.load(std::memory_order_acquire)) {
            const int64_t pause_t0 = esp_timer_get_time();
            while (paused_.load(std::memory_order_acquire) && !stop_req_.load(std::memory_order_acquire) &&
                    seek_request_.load(std::memory_order_acquire) == kNoSeek && (!on_sd || storage::sd_ready())) {
                if (fit_changed_.exchange(false, std::memory_order_acq_rel)) {
                    emit_cached_fit();
                }
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            clock_base_us += (esp_timer_get_time() - pause_t0);
            continue;
        }

        esp_extractor_frame_info_t frame{};
        const auto rr = esp_extractor_read_frame(ext, &frame);
        if (rr == ESP_EXTRACTOR_ERR_EOS || EXTRACTOR_IS_EOS(frame.frame_flag)) {
            if (frame.frame_buffer) esp_extractor_release_frame(ext, &frame);
            if (frame_index == 0) {
                // If an initial/end-of-file seek landed past the final video keyframe (common when
                // trailing audio extends container duration), step back cleanly before failing.
                if (seek_target != kNoSeek && seek_fallback_stage < 2) {
                    const uint32_t retry_ms = (seek_fallback_stage == 0 && seek_target > 1000)
                        ? (seek_target - 1000) : 0;
                    ++seek_fallback_stage;
                    if (esp_extractor_seek(ext, retry_ms) == ESP_EXTRACTOR_ERR_OK) {
                        if (vfmt == ESP_EXTRACTOR_VIDEO_FORMAT_H264 && !init_h264_decoder()) {
                            if (on_error_) on_error_("无法定位视频");
                            break;
                        }
                        if (audio_ctx && audio_ctx->queue) {
                            drain_video_audio_queue(audio_ctx->queue);
                            VideoAudioPkt rst{};
                            rst.reset = true;
                            (void)xQueueSend(audio_ctx->queue, &rst, 0);
                        }
                        seek_target = retry_ms;  // Render even the first frame before pausing.
                        have_first_pts = false;
                        prev_pts = 0;
                        continue;
                    }
                }
                if (on_error_) {
                    on_error_(vfmt == ESP_EXTRACTOR_VIDEO_FORMAT_H264
                                  ? "MP4 解码失败(请用H.264基线)" : "视频解码失败");
                }
                break;
            }
            if (on_end_) {
                reached_end = true;
                break;
            }
            if (esp_extractor_seek(ext, 0) != ESP_EXTRACTOR_ERR_OK) {
                break;
            }
            if (vfmt == ESP_EXTRACTOR_VIDEO_FORMAT_H264) {
                if (!init_h264_decoder()) break;
            }
            if (audio_ctx && audio_ctx->queue) {
                drain_video_audio_queue(audio_ctx->queue);
                VideoAudioPkt rst{};
                rst.reset = true;
                (void)xQueueSend(audio_ctx->queue, &rst, 0);
            }
            have_first_pts = false;
            prev_pts = 0;
            clock_base_us = esp_timer_get_time();
            just_looped = true;
            continue;
        }
        if (rr != ESP_EXTRACTOR_ERR_OK) {
            if (rr == ESP_EXTRACTOR_ERR_SKIPPED) {
                continue;
            }
            if (!stop_req_.load() && on_error_) on_error_("无法读取 MP4 帧");
            break;
        }
        if (frame.stream_type == ESP_EXTRACTOR_STREAM_TYPE_AUDIO) {
            if (seek_target == kNoSeek && audio_ctx && audio_ctx->queue && frame.frame_buffer &&
                    frame.frame_size > 0 && frame.frame_size <= 16384) {
                auto *copy = static_cast<uint8_t *>(heap_caps_malloc(frame.frame_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (copy) {
                    std::memcpy(copy, frame.frame_buffer, frame.frame_size);
                    VideoAudioPkt pkt{copy, frame.frame_size, false};
                    if (xQueueSend(audio_ctx->queue, &pkt, 0) != pdTRUE) {
                        VideoAudioPkt drop{};
                        if (xQueueReceive(audio_ctx->queue, &drop, 0) == pdTRUE) heap_caps_free(drop.data);
                        if (xQueueSend(audio_ctx->queue, &pkt, 0) != pdTRUE) heap_caps_free(copy);
                    }
                }
            }
            esp_extractor_release_frame(ext, &frame);
            continue;
        }
        if (frame.stream_type != ESP_EXTRACTOR_STREAM_TYPE_VIDEO || !frame.frame_buffer || frame.frame_size == 0) {
            esp_extractor_release_frame(ext, &frame);
            continue;
        }

        auto pixels = writable_frame();
        if (!pixels) {
            esp_extractor_release_frame(ext, &frame);
            break;
        }
        uint16_t *dst = pixels.get();
        int out_w = 0, out_h = 0, sw = src_w_.load(), sh = src_h_.load();
        bool decoded = false;
        FitMode eff_mode = FitMode::Auto;
        // Consume the flag before taking the mode snapshot. Changes during rendering
        // or the PTS wait must remain pending for a subsequent paused redraw.
        auto frame_viewport = [&]() {
            fit_changed_.exchange(false, std::memory_order_acq_rel);
            eff_mode = resolve_fit_mode(sw, sh, fit_mode());
            return compute_round_viewport(sw, sh, eff_mode);
        };
        esp_err_t jpeg_result = ESP_OK;

        if (vfmt == ESP_EXTRACTOR_VIDEO_FORMAT_H264) {
            esp_h264_dec_out_frame_t pic{};
            if (normalize_h264_sample_to_annexb(frame.frame_buffer, frame.frame_size, sample_annexb) &&
                    feed_h264_decoder(h264_dec, sample_annexb.data(), static_cast<uint32_t>(sample_annexb.size()), frame.pts, pic)) {
                esp_h264_dec_param_sw_handle_t param = nullptr;
                esp_h264_resolution_t res{};
                if (esp_h264_dec_sw_get_param_hd(h264_dec, &param) == ESP_H264_ERR_OK &&
                        esp_h264_dec_get_resolution(param, &res) == ESP_H264_ERR_OK &&
                        complete_i420_picture(pic, res)) {
                    sw = res.width;
                    sh = res.height;
                    src_w_.store(sw, std::memory_order_release);
                    src_h_.store(sh, std::memory_order_release);
                    const Viewport vp = frame_viewport();
                    convert_i420_to_rgb565_viewport(pic.outbuf, sw, sh, dst, vp, eff_mode == FitMode::AdaptiveCircle);
                    const size_t i420_sz = static_cast<size_t>(sw) * sh * 3 / 2;
                    if (i420_sz > last_raw_cap) {
                        heap_caps_free(last_raw);
                        last_raw = static_cast<uint8_t *>(heap_caps_malloc(i420_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                        last_raw_cap = last_raw ? i420_sz : 0;
                    }
                    if (last_raw && i420_sz <= last_raw_cap) {
                        std::memcpy(last_raw, pic.outbuf, i420_sz);
                        last_raw_w = sw;
                        last_raw_h = sh;
                    }
                    out_w = vp.dst_w;
                    out_h = vp.dst_h;
                    decoded = true;
                }
            }
        } else {
            jpeg_result = jpeg.decode(frame.frame_buffer, frame.frame_size);
            // A failed direct decode may have partially overwritten the previous image.
            last_raw_w = jpeg.w;
            last_raw_h = jpeg.h;
            if (jpeg_result == ESP_OK) {
                sw = jpeg.w;
                sh = jpeg.h;
                src_w_.store(sw, std::memory_order_release);
                src_h_.store(sh, std::memory_order_release);
                const Viewport vp = frame_viewport();
                resize_rgb565_viewport(jpeg.pixels.get(), sw, sh, dst, vp, eff_mode == FitMode::AdaptiveCircle);
                out_w = vp.dst_w;
                out_h = vp.dst_h;
                decoded = true;
            }
        }

        const uint32_t pts_ms = frame.pts;
        esp_extractor_release_frame(ext, &frame);

        if (!decoded) {
            if (jpeg_result == ESP_ERR_NO_MEM) {
                if (on_error_) on_error_("内存不足");
                break;
            }
            vTaskDelay(1);
            continue;
        }
        if (seek_target != kNoSeek) {
            if (pts_ms < seek_target) continue;
            seek_target = kNoSeek;
        }

        if (!have_first_pts) {
            first_pts = pts_ms;
            have_first_pts = true;
            clock_base_us = esp_timer_get_time();
        } else {
            const uint32_t rel_pts = (pts_ms >= first_pts) ? (pts_ms - first_pts) : (prev_pts + fallback_frame_ms);
            const int64_t target_us = clock_base_us + static_cast<int64_t>(rel_pts) * 1000LL;
            const int64_t now_us = esp_timer_get_time();
            if (target_us > now_us + 2000LL) {
                int64_t wait_ms = (target_us - now_us) / 1000LL;
                if (wait_ms > 500) {
                    clock_base_us = now_us - static_cast<int64_t>(rel_pts) * 1000LL;
                } else {
                    while (wait_ms > 0 && !stop_req_.load(std::memory_order_acquire) &&
                           !paused_.load(std::memory_order_acquire)) {
                        const int64_t step = std::min<int64_t>(wait_ms, 20);
                        vTaskDelay(pdMS_TO_TICKS(step));
                        wait_ms -= step;
                    }
                }
            } else if (now_us > target_us + 250000LL) {
                clock_base_us = now_us - static_cast<int64_t>(rel_pts) * 1000LL;
            }
            prev_pts = rel_pts;
        }

        if (stop_req_.load(std::memory_order_acquire)) break;

        if (frame_index == 0) {
            const bool h264 = vfmt == ESP_EXTRACTOR_VIDEO_FORMAT_H264;
            ESP_LOGI(TAG, "MP4 %s first frame source=%dx%d decoded=%dx%d target=%dx%d",
                     h264 ? "H264" : "MJPEG", h264 ? sw : jpeg.source_w, h264 ? sh : jpeg.source_h,
                     sw, sh, out_w, out_h);
        }
        ++frame_index;
        const uint32_t shown_pts = on_end_ ? pts_ms : (pts_ms >= first_pts ? pts_ms - first_pts : 0);
        last_shown_pts = shown_pts;
        const int pct = dur_ms > 0
                            ? static_cast<int>(std::min<uint64_t>(100ULL, (static_cast<uint64_t>(shown_pts) * 100ULL) / dur_ms))
                            : 0;
        VideoFrameInfo info{};
        info.pixels = std::move(pixels);
        info.width = out_w;
        info.height = out_h;
        info.src_width = sw;
        info.src_height = sh;
        info.pts_ms = shown_pts;
        info.duration_ms = dur_ms;
        info.frame_index = frame_index;
        info.progress_pct = pct;
        info.has_audio = has_audio_.load(std::memory_order_acquire);
        info.looped = just_looped;
        info.effective_fit = eff_mode;
        just_looped = false;

        if (on_frame_) on_frame_(info);
        taskYIELD();
    }

    const int64_t played_ms = std::max<int64_t>(1, (esp_timer_get_time() - play_start_us) / 1000LL);
    ESP_LOGI(TAG, "MP4 playback done: %lu frames in %lld ms (%.1f fps)",
             static_cast<unsigned long>(frame_index), static_cast<long long>(played_ms),
             static_cast<double>(frame_index) * 1000.0 / static_cast<double>(played_ms));
    shutdown_audio();
    heap_caps_free(last_raw);
    if (h264_dec) {
        esp_h264_dec_close(h264_dec);
        esp_h264_dec_del(h264_dec);
    }
    esp_extractor_close(ext);
    std::fclose(fctx.fp);
    heap_caps_free(fctx.io_buf);
    if (reached_end && !stop_req_.load(std::memory_order_acquire)) on_end_();
}

void VideoPlayer::run_mjpg_loop()
{
    ScopedVideoPerfBoost perf_boost;
    MjpgStream stream(path_);
    if (!stream.open()) {
        if (on_error_) on_error_("无法打开录像");
        return;
    }
    MjpegSurface jpeg;
    bool shown = false;
    auto emit_frame = [&](bool looped) {
        auto pixels = writable_frame();
        if (!pixels) return false;
        const int jw = jpeg.w, jh = jpeg.h;
        fit_changed_.exchange(false, std::memory_order_acq_rel);
        const FitMode eff_mode = resolve_fit_mode(jw, jh, fit_mode());
        const Viewport vp = compute_round_viewport(jw, jh, eff_mode);
        resize_rgb565_viewport(jpeg.pixels.get(), jw, jh, pixels.get(), vp, eff_mode == FitMode::AdaptiveCircle);
        src_w_.store(jw, std::memory_order_release);
        src_h_.store(jh, std::memory_order_release);
        const uint32_t est_dur_ms = stream.estimated_frames > 0 ? stream.estimated_frames * 100U : 0;
        duration_ms_.store(est_dur_ms, std::memory_order_release);
        const int pct = stream.file_size > 0
                            ? static_cast<int>(std::min<size_t>(100, (stream.current_offset * 100ULL) / stream.file_size))
                            : 0;
        VideoFrameInfo info{};
        info.pixels = std::move(pixels);
        info.width = vp.dst_w;
        info.height = vp.dst_h;
        info.src_width = jw;
        info.src_height = jh;
        info.pts_ms = stream.frame_index * 100U;
        info.duration_ms = est_dur_ms;
        info.frame_index = stream.frame_index;
        info.progress_pct = pct;
        info.has_audio = false;
        info.looped = looped;
        info.effective_fit = eff_mode;
        if (!shown) {
            ESP_LOGI(TAG, "MJPG first frame source=%dx%d decoded=%dx%d target=%dx%d",
                     jpeg.source_w, jpeg.source_h, jw, jh, vp.dst_w, vp.dst_h);
            shown = true;
        }
        if (on_frame_) on_frame_(info);
        return true;
    };
    bool reached_end = false;
    while (!stop_req_.load(std::memory_order_acquire)) {
        if (!storage::sd_ready() && stream.sd) break;
        const uint32_t seek_ms = seek_request_.exchange(kNoSeek, std::memory_order_acq_rel);
        if (seek_ms != kNoSeek) {
            const uint32_t target = seek_ms / 100U;
            if (target < stream.frame_index && !stream.rewind()) break;
            while (stream.frame_index < target && !stop_req_.load(std::memory_order_acquire) &&
                    seek_request_.load(std::memory_order_acquire) == kNoSeek && stream.read_frame(false)) {
                taskYIELD();
            }
            if (seek_request_.load(std::memory_order_acquire) != kNoSeek) continue;
        } else if (video_output_blocked() || (paused_.load(std::memory_order_acquire) && jpeg.w > 0 && jpeg.h > 0)) {
            if (fit_changed_.load(std::memory_order_acquire) && !emit_frame(false)) break;
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }
        const int64_t t0 = esp_timer_get_time();
        const uint32_t prev_idx = stream.frame_index;
        // Loop only after a real frame was presented. A file containing only
        // undecodable JPEGs must signal an error even in the looping file viewer.
        const size_t jlen = stream.read_frame(shown && !on_end_);
        if (jlen == 0) {
            if (!shown || std::ferror(stream.file) || !std::feof(stream.file)) {
                if (on_error_) on_error_("无法播放录像");
            } else {
                reached_end = static_cast<bool>(on_end_);
            }
            break;
        }
        const auto result = jpeg.decode(stream.jpeg, jlen);
        if (result == ESP_OK) {
            if (!emit_frame(stream.frame_index < prev_idx)) break;
        } else if (result == ESP_ERR_NO_MEM) {
            if (on_error_) on_error_("内存不足");
            break;
        }
        const int64_t spent_ms = (esp_timer_get_time() - t0) / 1000LL;
        vTaskDelay(pdMS_TO_TICKS(spent_ms < 95 ? 95 - spent_ms : 5));
    }
    if (reached_end && !stop_req_.load(std::memory_order_acquire)) on_end_();
}

/* ==================== Real MP4 Camera Recorder (H.264 + AAC-LC audio + MJPEG fallback) ==================== */

Mp4Recorder::~Mp4Recorder()
{
    close_resources(false);
}

bool Mp4Recorder::open_muxer_locked()
{
    ensure_mp4_muxer_registered();
    mp4_muxer_config_t mcfg{};
    mcfg.base_config.muxer_type = ESP_MUXER_TYPE_MP4;
    // IMPORTANT: Never use moov_before_mdat=true with ESP_MUXER_MAX_SLICE_DURATION (0xFFFFFFFF)!
    // esp_muxer pre-allocates (slice_duration / min_packet_duration) * 8 bytes before mdat,
    // which created a 687 MB zero-filled hole on FAT32. Writing mdat sequentially and appending
    // moov at close gives instant start/stop, exact file size, and full MP4 compatibility.
    mcfg.base_config.slice_duration = 3600000; // 1 hour max single recording
    mcfg.base_config.ctx = this;
    mcfg.base_config.ram_cache_size = 0; // Custom PSRAM-buffered writer avoids internal SRAM alloc
    mcfg.base_config.url_pattern_ex = [](esp_muxer_slice_info_t *info, void *ctx) -> int {
        auto *self = static_cast<Mp4Recorder *>(ctx);
        if (!self || !info || !info->file_path || info->len <= 0) return -1;
        std::snprintf(info->file_path, static_cast<size_t>(info->len), "%s", self->path_.c_str());
        return 0;
    };
    mcfg.display_in_order = true;
    mcfg.moov_before_mdat = false;

    muxer_ = esp_muxer_open(&mcfg.base_config, sizeof(mcfg));
    if (!muxer_) {
        ESP_LOGE(TAG, "esp_muxer_open(MP4) failed");
        return false;
    }
    esp_muxer_file_writer_t writer{};
    writer.on_open = mux_on_open;
    writer.on_write = mux_on_write;
    writer.on_seek = mux_on_seek;
    writer.on_close = mux_on_close;
    if (esp_muxer_set_file_writer(muxer_, &writer) != ESP_MUXER_ERR_OK) {
        ESP_LOGW(TAG, "esp_muxer_set_file_writer failed, using default writer");
    }
    return true;
}

bool Mp4Recorder::flush_pending_audio_locked()
{
    if (!muxer_ || !video_stream_added_ || !audio_stream_added_) return true;
    bool ok = true;
    for (auto &item : pending_audio_) {
        if (item.data.empty()) continue;
        esp_muxer_audio_packet_t apkt{};
        apkt.data = item.data.data();
        apkt.len = static_cast<int>(item.data.size());
        apkt.pts = item.pts_ms;
        if (esp_muxer_add_audio_packet(muxer_, audio_stream_idx_, &apkt) == ESP_MUXER_ERR_OK) {
            audio_packets_.fetch_add(1, std::memory_order_relaxed);
        } else {
            ok = false;
        }
    }
    pending_audio_.clear();
    return ok;
}

bool Mp4Recorder::begin(const std::string &partial_path, int out_w, int out_h, int fps,
                        bool enable_audio, VideoCodec codec)
{
    close_resources(false);
    std::lock_guard<std::mutex> lock(mux_mu_);
    path_ = partial_path;
    codec_ = codec;
    const int align_mask = (codec_ == VideoCodec::H264) ? ~15 : ~7;
    out_w_ = (out_w > 0 ? out_w : 640) & align_mask;
    out_h_ = (out_h > 0 ? out_h : 352) & align_mask;
    fps_ = std::clamp(fps, 5, 25);
    frames_written_.store(0, std::memory_order_release);
    audio_packets_.store(0, std::memory_order_release);
    last_video_pts_ms_ = 0;
    video_stream_added_ = false;
    audio_stream_added_ = false;
    audio_enabled_ = false;
    audio_samples_fed_ = 0;
    pcm_accum_.clear();
    pending_audio_.clear();

    if (!open_muxer_locked()) {
        return false;
    }

    if (enable_audio) {
        esp_aac_enc_config_t acfg{};
        acfg.sample_rate = 16000;
        acfg.channel = 1;
        acfg.bits_per_sample = 16;
        acfg.bitrate = 32000;
        acfg.adts_used = false;
        if (esp_aac_enc_open(&acfg, sizeof(acfg), &aac_enc_) == ESP_AUDIO_ERR_OK && aac_enc_) {
            int in_sz = 2048, out_sz = 1536;
            (void)esp_aac_enc_get_frame_size(aac_enc_, &in_sz, &out_sz);
            aac_in_samples_ = std::max(512, in_sz / 2);
            aac_out_cap_ = std::max(1536, out_sz);
            aac_out_buf_ = static_cast<uint8_t *>(heap_caps_malloc(static_cast<size_t>(aac_out_cap_),
                                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (aac_out_buf_) {
                audio_enabled_ = true;
                pcm_accum_.reserve(static_cast<size_t>(aac_in_samples_) * 2);
            } else {
                esp_aac_enc_close(aac_enc_);
                aac_enc_ = nullptr;
            }
        } else {
            ESP_LOGW(TAG, "Recording AAC encoder unavailable; continuing video-only");
        }
    }

    if (codec_ == VideoCodec::Mjpeg) {
        const size_t min_bs = std::max<size_t>(static_cast<size_t>(out_w_) * out_h_, 192 * 1024);
        bs_buf_ = hw_jpeg::alloc_encoder_output(min_bs, &bs_cap_);
        if (!bs_buf_ || bs_cap_ == 0) {
            ESP_LOGE(TAG, "Failed to allocate HW JPEG bitstream buffer");
            return false;
        }
        ESP_LOGI(TAG, "MP4 recorder started: MJPEG%s %dx%d @ %dfps target -> %s",
                 audio_enabled_ ? "+AAC" : "", out_w_, out_h_, fps_, path_.c_str());
        return true;
    }

    const size_t yuv_bytes = static_cast<size_t>(out_w_) * out_h_ * 3 / 2;
    bs_cap_ = std::max<size_t>(yuv_bytes, 160 * 1024);
    bs_buf_ = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, bs_cap_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!bs_buf_) return false;

    esp_h264_enc_cfg_sw_t ecfg{};
    ecfg.pic_type = ESP_H264_RAW_FMT_I420;
    ecfg.gop = static_cast<uint8_t>(std::min(50, fps_ * 2));
    ecfg.fps = static_cast<uint8_t>(fps_);
    ecfg.res.width = static_cast<uint16_t>(out_w_);
    ecfg.res.height = static_cast<uint16_t>(out_h_);
    ecfg.rc.bitrate = 650000;
    ecfg.rc.qp_min = 24;
    ecfg.rc.qp_max = 40;

    esp_h264_enc_handle_t enc = nullptr;
    if (esp_h264_enc_sw_new(&ecfg, &enc) != ESP_H264_ERR_OK || !enc ||
            esp_h264_enc_open(enc) != ESP_H264_ERR_OK) {
        if (enc) esp_h264_enc_del(enc);
        ESP_LOGE(TAG, "Could not start the recording H.264 encoder");
        return false;
    }
    h264_enc_ = enc;
    ESP_LOGI(TAG, "MP4 recorder started: H.264%s %dx%d @ %dfps target -> %s",
             audio_enabled_ ? "+AAC" : "", out_w_, out_h_, fps_, path_.c_str());
    return true;
}

bool Mp4Recorder::write_audio_pcm_16k(const int16_t *samples, size_t sample_count, uint32_t /*pts_ms*/)
{
    if (!samples || sample_count == 0) return true;
    std::lock_guard<std::mutex> lock(mux_mu_);
    if (!muxer_ || !audio_enabled_ || !aac_enc_ || !aac_out_buf_) return true;

    pcm_accum_.insert(pcm_accum_.end(), samples, samples + sample_count);
    while (static_cast<int>(pcm_accum_.size()) >= aac_in_samples_) {
        esp_audio_enc_in_frame_t in{};
        in.buffer = reinterpret_cast<uint8_t *>(pcm_accum_.data());
        in.len = static_cast<uint32_t>(aac_in_samples_ * sizeof(int16_t));
        esp_audio_enc_out_frame_t out{};
        out.buffer = aac_out_buf_;
        out.len = static_cast<uint32_t>(aac_out_cap_);

        const uint32_t pkt_pts = static_cast<uint32_t>((audio_samples_fed_ * 1000ULL) / 16000ULL);
        const auto err = esp_aac_enc_process(aac_enc_, &in, &out);
        pcm_accum_.erase(pcm_accum_.begin(), pcm_accum_.begin() + aac_in_samples_);
        audio_samples_fed_ += static_cast<uint64_t>(aac_in_samples_);

        if (err != ESP_AUDIO_ERR_OK || out.encoded_bytes == 0) continue;

        if (!video_stream_added_) {
            if (pending_audio_.size() < 48) {
                PendingAudioPkt p{};
                p.data.assign(aac_out_buf_, aac_out_buf_ + out.encoded_bytes);
                p.pts_ms = pkt_pts;
                pending_audio_.push_back(std::move(p));
            }
            continue;
        }
        if (audio_stream_added_) {
            esp_muxer_audio_packet_t apkt{};
            apkt.data = aac_out_buf_;
            apkt.len = static_cast<int>(out.encoded_bytes);
            apkt.pts = pkt_pts;
            if (esp_muxer_add_audio_packet(muxer_, audio_stream_idx_, &apkt) == ESP_MUXER_ERR_OK) {
                audio_packets_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    return true;
}

bool Mp4Recorder::write_rgb565_frame(const uint16_t *rgb565, size_t bytes, uint32_t pts_ms,
                                     FrameTimes &times, int jpeg_quality)
{
    const size_t need = static_cast<size_t>(out_w_) * out_h_ * sizeof(uint16_t);
    if (!rgb565 || codec_ != VideoCodec::Mjpeg || !bs_buf_ || bytes < need) return false;

    size_t jpg_len = 0;
    const int64_t started_us = esp_timer_get_time();
    const bool enc_ok = hw_jpeg::encode_rgb565_into(rgb565, out_w_, out_h_, std::clamp(jpeg_quality, 45, 90),
                                                    bs_buf_, bs_cap_, &jpg_len, true);
    const int64_t encoded_us = esp_timer_get_time();
    times = {encoded_us - started_us, 0};
    if (!enc_ok || jpg_len == 0 || jpg_len > bs_cap_) {
        ESP_LOGE(TAG, "MJPEG frame encode failed (len=%u)", static_cast<unsigned>(jpg_len));
        return false;
    }

    std::lock_guard<std::mutex> lock(mux_mu_);
    if (!muxer_) return false;
    if (!video_stream_added_) {
        esp_muxer_video_stream_info_t vinfo{};
        vinfo.codec = ESP_MUXER_VDEC_MJPEG;
        vinfo.width = static_cast<uint16_t>(out_w_);
        vinfo.height = static_cast<uint16_t>(out_h_);
        vinfo.fps = static_cast<uint8_t>(fps_);
        vinfo.min_packet_duration = static_cast<uint32_t>(1000 / fps_);
        vinfo.codec_spec_info = nullptr;
        vinfo.spec_info_len = 0;
        if (esp_muxer_add_video_stream(muxer_, &vinfo, &video_stream_idx_) != ESP_MUXER_ERR_OK) {
            ESP_LOGE(TAG, "esp_muxer_add_video_stream(MJPEG) failed");
            return false;
        }
        video_stream_added_ = true;
        if (audio_enabled_) {
            // AAC-LC (2), 16 kHz (index 8), mono (1).
            static uint8_t kAacAsc16kMono[2] = {0x14, 0x08};
            esp_muxer_audio_stream_info_t ainfo{};
            ainfo.codec = ESP_MUXER_ADEC_AAC;
            ainfo.channel = 1;
            ainfo.bits_per_sample = 16;
            ainfo.sample_rate = 16000;
            ainfo.min_packet_duration = 64;
            ainfo.codec_spec_info = kAacAsc16kMono;
            ainfo.spec_info_len = sizeof(kAacAsc16kMono);
            if (esp_muxer_add_audio_stream(muxer_, &ainfo, &audio_stream_idx_) == ESP_MUXER_ERR_OK) {
                audio_stream_added_ = true;
                flush_pending_audio_locked();
            } else {
                ESP_LOGW(TAG, "esp_muxer_add_audio_stream(AAC) failed; continuing video-only");
                audio_enabled_ = false;
            }
        }
    }

    const uint32_t mono_pts = frames_written_.load(std::memory_order_relaxed) == 0
                                  ? pts_ms
                                  : std::max(pts_ms, last_video_pts_ms_ + 1U);
    last_video_pts_ms_ = mono_pts;

    esp_muxer_video_packet_t pkt{};
    pkt.data = bs_buf_;
    pkt.len = static_cast<int>(jpg_len);
    pkt.pts = mono_pts;
    pkt.dts = mono_pts;
    pkt.key_frame = true;
    if (esp_muxer_add_video_packet(muxer_, video_stream_idx_, &pkt) != ESP_MUXER_ERR_OK) {
        ESP_LOGE(TAG, "esp_muxer_add_video_packet(MJPEG) failed");
        return false;
    }
    times.mux_us = esp_timer_get_time() - encoded_us;
    frames_written_.fetch_add(1, std::memory_order_release);
    return true;
}

bool Mp4Recorder::write_i420_frame(uint8_t *i420, size_t bytes, uint32_t pts_ms, FrameTimes &times)
{
    if (!i420 || !h264_enc_ || !bs_buf_ || bytes != static_cast<size_t>(out_w_) * out_h_ * 3 / 2) return false;

    esp_h264_enc_in_frame_t in{};
    in.raw_data.buffer = i420;
    in.raw_data.len = static_cast<uint32_t>(bytes);
    in.pts = pts_ms;

    esp_h264_enc_out_frame_t out{};
    out.raw_data.buffer = bs_buf_;
    out.raw_data.len = static_cast<uint32_t>(bs_cap_);

    const int64_t started_us = esp_timer_get_time();
    const auto er = esp_h264_enc_process(static_cast<esp_h264_enc_handle_t>(h264_enc_), &in, &out);
    const int64_t encoded_us = esp_timer_get_time();
    times = {encoded_us - started_us, 0};
    if (er != ESP_H264_ERR_OK || out.length > bs_cap_) {
        ESP_LOGE(TAG, "H.264 frame encode failed: %d", static_cast<int>(er));
        return false;
    }
    if (out.length == 0 || out.frame_type == ESP_H264_FRAME_TYPE_INVALID) return true;

    std::lock_guard<std::mutex> lock(mux_mu_);
    if (!muxer_) return false;
    if (!video_stream_added_) {
        std::vector<uint8_t> sps_pps;
        if (!extract_sps_pps_annexb(out.raw_data.buffer, out.length, sps_pps)) {
            return true;
        }
        esp_muxer_video_stream_info_t vinfo{};
        vinfo.codec = ESP_MUXER_VDEC_H264;
        vinfo.width = static_cast<uint16_t>(out_w_);
        vinfo.height = static_cast<uint16_t>(out_h_);
        vinfo.fps = static_cast<uint8_t>(fps_);
        vinfo.min_packet_duration = static_cast<uint32_t>(1000 / fps_);
        vinfo.codec_spec_info = sps_pps.data();
        vinfo.spec_info_len = static_cast<int>(sps_pps.size());
        if (esp_muxer_add_video_stream(muxer_, &vinfo, &video_stream_idx_) != ESP_MUXER_ERR_OK) {
            ESP_LOGE(TAG, "esp_muxer_add_video_stream(H264) failed");
            return false;
        }
        video_stream_added_ = true;
        if (audio_enabled_) {
            // AAC-LC (2), 16 kHz (index 8), mono (1).
            static uint8_t kAacAsc16kMono[2] = {0x14, 0x08};
            esp_muxer_audio_stream_info_t ainfo{};
            ainfo.codec = ESP_MUXER_ADEC_AAC;
            ainfo.channel = 1;
            ainfo.bits_per_sample = 16;
            ainfo.sample_rate = 16000;
            ainfo.min_packet_duration = 64;
            ainfo.codec_spec_info = kAacAsc16kMono;
            ainfo.spec_info_len = sizeof(kAacAsc16kMono);
            if (esp_muxer_add_audio_stream(muxer_, &ainfo, &audio_stream_idx_) == ESP_MUXER_ERR_OK) {
                audio_stream_added_ = true;
                flush_pending_audio_locked();
            } else {
                ESP_LOGW(TAG, "esp_muxer_add_audio_stream(AAC) failed; continuing video-only");
                audio_enabled_ = false;
            }
        }
    }

    const uint32_t mono_pts = frames_written_.load(std::memory_order_relaxed) == 0
                                  ? pts_ms
                                  : std::max(pts_ms, last_video_pts_ms_ + 1U);
    last_video_pts_ms_ = mono_pts;

    esp_muxer_video_packet_t pkt{};
    pkt.data = out.raw_data.buffer;
    pkt.len = static_cast<int>(out.length);
    pkt.pts = mono_pts;
    pkt.dts = mono_pts;
    pkt.key_frame = (out.frame_type == ESP_H264_FRAME_TYPE_IDR || out.frame_type == ESP_H264_FRAME_TYPE_I);
    if (esp_muxer_add_video_packet(muxer_, video_stream_idx_, &pkt) != ESP_MUXER_ERR_OK) {
        ESP_LOGE(TAG, "esp_muxer_add_video_packet(H264) failed");
        return false;
    }
    times.mux_us = esp_timer_get_time() - encoded_us;
    frames_written_.fetch_add(1, std::memory_order_release);
    return true;
}

bool Mp4Recorder::finish()
{
    const bool has_video = muxer_ && video_stream_added_ && frames_written() > 0;
    return close_resources(has_video) && has_video;
}

void Mp4Recorder::abort()
{
    close_resources(false);
}

bool Mp4Recorder::close_resources(bool keep_file)
{
    std::lock_guard<std::mutex> lock(mux_mu_);
    bool closed = false;
    if (muxer_) {
        closed = esp_muxer_close(muxer_) == ESP_MUXER_ERR_OK;
        muxer_ = nullptr;
    }
    if (aac_enc_) {
        esp_aac_enc_close(aac_enc_);
        aac_enc_ = nullptr;
    }
    if (h264_enc_) {
        auto enc = static_cast<esp_h264_enc_handle_t>(h264_enc_);
        esp_h264_enc_close(enc);
        esp_h264_enc_del(enc);
        h264_enc_ = nullptr;
    }
    heap_caps_free(bs_buf_);
    bs_buf_ = nullptr;
    heap_caps_free(aac_out_buf_);
    aac_out_buf_ = nullptr;
    pcm_accum_.clear();
    pending_audio_.clear();
    if (!keep_file && !path_.empty()) {
        std::remove(path_.c_str());
    }
    path_.clear();
    video_stream_added_ = false;
    audio_stream_added_ = false;
    audio_enabled_ = false;
    return closed;
}

/* ==================== Thumbnails & First-Frame Decoding ==================== */

bool decode_video_first_frame_rgb565(const char *path, uint16_t *dst_rgb565,
                                     int max_w, int max_h, int *out_w, int *out_h,
                                     int *duration_sec)
{
    if (!path || !dst_rgb565 || max_w <= 0 || max_h <= 0) return false;
    const bool on_sd = std::string_view(path).starts_with("/sdcard/");
    storage::SdAccess sd(on_sd);
    if (on_sd && !sd) return false;

    if (is_mp4_file(path)) {
        return run_on_core1([&] {
            return decode_mp4_first_frame_on_core1(path, dst_rgb565, max_w, max_h, out_w, out_h, duration_sec);
        });
    }

    struct stat st{};
    size_t fsz = 0;
    if (stat(path, &st) == 0 && st.st_size > 0) {
        fsz = static_cast<size_t>(st.st_size);
    }
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    auto *jbuf = static_cast<uint8_t *>(heap_caps_malloc(kMaxJpegFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    bool ok = false;
    if (jbuf) {
        const size_t jlen = read_first_jpeg_frame(f, jbuf, kMaxJpegFrameBytes);
        if (jlen > 0) {
            ok = hw_jpeg::decode_to_rgb565(jbuf, jlen, dst_rgb565, max_w, max_h, out_w, out_h);
            if (duration_sec) {
                const int frames = (fsz > 0 && jlen > 0) ? std::max(1, static_cast<int>(fsz / jlen)) : 1;
                *duration_sec = std::max(1, (frames + 5) / 10);
            }
        }
        heap_caps_free(jbuf);
    }
    std::fclose(f);
    return ok;
}

bool decode_square_thumbnail_rgb565(const char *path, bool is_video,
                                    uint16_t *dst_square, int thumb_size,
                                    int *est_duration_sec,
                                    uint32_t corner_bg_hex)
{
    const bool on_sd = path && std::string_view(path).starts_with("/sdcard/");
    storage::SdAccess sd(on_sd);
    if (on_sd && !sd) return false;
    if (!path || !dst_square || thumb_size <= 0) return false;

    auto *tmp = static_cast<uint16_t *>(heap_caps_aligned_alloc(
        16, static_cast<size_t>(kDecodeTempMax) * kDecodeTempMax * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
    if (!tmp) return false;

    int w = 0, h = 0;
    bool ok = false;

    if (!is_video) {
        ok = hw_jpeg::decode_file_to_rgb565(path, 2 * 1024 * 1024, tmp, kDecodeTempMax, kDecodeTempMax, &w, &h);
    } else {
        ok = decode_video_first_frame_rgb565(path, tmp, kDecodeTempMax, kDecodeTempMax, &w, &h, est_duration_sec);
    }

    if (ok && w > 0 && h > 0) {
        crop_resize_square_rgb565(tmp, w, h, dst_square, thumb_size);
        round_corners_rgb565(dst_square, thumb_size, 14, hex_to_rgb565(corner_bg_hex));
    }
    heap_caps_free(tmp);
    return ok && w > 0 && h > 0;
}

} // namespace media_decoder
