#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace camera_zoom_math {

constexpr float kMinZoom = 1.0f;
constexpr float kMaxZoom = 3.2f;
constexpr int kPreviewBaseScaleN = 5;  // 1152x704 * 5/16 = 360x220
constexpr int kPreviewMaxScaleN = 16;  // 360x220  * 16/16 = 360x220 (3.2x lossless!)

struct PpaZoomPlan {
    int block_w = 0;
    int block_h = 0;
    int off_x = 0;
    int off_y = 0;
    int out_w = 0;
    int out_h = 0;
    int out_off_x = 0;
    int out_off_y = 0;
    int scale_n = 16;
    float scale = 1.0f;
    float actual_zoom = 1.0f;
    bool valid = false;
};

struct Resolution {
    int width = 0;
    int height = 0;
};

/* Snap requested digital zoom to exact hardware PPA preview steps (1.0x..3.2x in 0.2x steps). */
inline float quantize_zoom(float zoom)
{
    const float clamped = std::clamp(zoom, kMinZoom, kMaxZoom);
    const int n = std::clamp(static_cast<int>(std::lround(clamped * kPreviewBaseScaleN)),
                             kPreviewBaseScaleN, kPreviewMaxScaleN);
    return static_cast<float>(n) / static_cast<float>(kPreviewBaseScaleN);
}

/* Exact ESP32-S31 PPA SRM scaled dimension formula (see esp_driver_ppa/src/ppa_srm.c:235):
   scale_int = scale_n / 16, scale_frag = scale_n % 16,
   new_dim = scale_int * block + (scale_frag * block) / 16 == (block * scale_n) / 16. */
constexpr int ppa_scaled_dim(int block, int scale_n)
{
    return (block * scale_n) / 16;
}

inline PpaZoomPlan build_ppa_plan(int in_w, int in_h, int base_crop_w, int base_crop_h,
                                  int target_out_w, int target_out_h, float zoom,
                                  bool even_in_x = true, int forced_scale_n = 0)
{
    PpaZoomPlan p{};
    if (in_w < 64 || in_h < 64 || base_crop_w <= 0 || base_crop_h <= 0 ||
        target_out_w <= 0 || target_out_h <= 0 || base_crop_w > in_w || base_crop_h > in_h) {
        return p;
    }

    const float z = quantize_zoom(zoom);
    int scale_n = forced_scale_n;
    if (scale_n <= 0) {
        const float base_n = (static_cast<float>(target_out_w) * 16.0f) / static_cast<float>(base_crop_w);
        scale_n = std::clamp(static_cast<int>(std::lround(base_n * z)), 1, 15 * 16);
    }

    const int x_step = even_in_x ? 2 : 1;
    // Choose the smallest valid input block that reaches target_out_w without exceeding it.
    int bw = (target_out_w * 16 + scale_n - 1) / scale_n;
    if (even_in_x && (bw & 1)) ++bw;
    if (bw > in_w) bw = even_in_x ? (in_w & ~1) : in_w;
    while (bw >= x_step && ppa_scaled_dim(bw, scale_n) > target_out_w) {
        bw -= x_step;
    }

    int bh = (target_out_h * 16 + scale_n - 1) / scale_n;
    if (bh > in_h) bh = in_h;
    while (bh >= 2 && ppa_scaled_dim(bh, scale_n) > target_out_h) {
        --bh;
    }

    if (bw < 2 || bh < 2) return p;

    const int out_w = ppa_scaled_dim(bw, scale_n);
    const int out_h = ppa_scaled_dim(bh, scale_n);
    if (out_w <= 0 || out_h <= 0 || out_w > target_out_w || out_h > target_out_h) return p;

    int off_x = (in_w - bw) / 2;
    if (even_in_x) off_x &= ~1;
    const int off_y = (in_h - bh) / 2;
    if (off_x < 0 || off_y < 0 || off_x + bw > in_w || off_y + bh > in_h) return p;

    p.block_w = bw;
    p.block_h = bh;
    p.off_x = off_x;
    p.off_y = off_y;
    p.out_w = out_w;
    p.out_h = out_h;
    p.out_off_x = (target_out_w - out_w) / 2;
    p.out_off_y = (target_out_h - out_h) / 2;
    p.scale_n = scale_n;
    p.scale = static_cast<float>(scale_n) / 16.0f;
    p.actual_zoom = static_cast<float>(base_crop_w) / static_cast<float>(bw);
    p.valid = true;
    return p;
}

/* Preview plan into the 360x360 round panel (wide sits centered horizontally at y=48..268). */
inline PpaZoomPlan plan_preview_ppa(int in_w, int in_h, bool fullscreen, float zoom, int *out_dst_y = nullptr)
{
    const float z = quantize_zoom(zoom);
    if (fullscreen) {
        if (out_dst_y) *out_dst_y = 0;
        if (in_w >= 720 && in_h >= 720) {
            return build_ppa_plan(in_w, in_h, 720, 720, 360, 360, z, true);
        }
        const int sq = std::min(in_w, in_h) & ~1;
        return build_ppa_plan(in_w, in_h, sq, sq, 360, 360, z, true);
    }
    if (in_w >= 1152 && in_h >= 704) {
        const int n = std::clamp(static_cast<int>(std::lround(z * kPreviewBaseScaleN)),
                                 kPreviewBaseScaleN, kPreviewMaxScaleN);
        if (out_dst_y) *out_dst_y = 48;
        return build_ppa_plan(in_w, in_h, 1152, 704, 360, 220, z, true, n);
    }
    const int base_w = in_w & ~1;
    const int base_h = in_h;
    const int out_h = std::clamp((360 * base_h) / std::max(1, base_w), 16, 360);
    if (out_dst_y) *out_dst_y = std::max(0, (360 - out_h) / 2 - 12);
    return build_ppa_plan(in_w, in_h, base_w, base_h, 360, out_h, z, true);
}

/* Recording plan (640x352 wide or 360x360 square) with live HW digital zoom. */
inline PpaZoomPlan plan_record_ppa(int in_w, int in_h, int rec_w, int rec_h, bool fullscreen, float zoom)
{
    const float z = quantize_zoom(zoom);
    if (fullscreen || (rec_w == 360 && rec_h == 360)) {
        const int sq = (in_w >= 720 && in_h >= 720) ? 720 : (std::min(in_w, in_h) & ~1);
        return build_ppa_plan(in_w, in_h, sq, sq, rec_w, rec_h, z, true);
    }
    if (in_w >= 1280 && in_h >= 704) {
        return build_ppa_plan(in_w, in_h, 1280, 704, rec_w, rec_h, z, true);
    }
    int base_w = in_w & ~1;
    int base_h = in_h;
    if (base_w * rec_h > base_h * rec_w) base_w = (base_h * rec_w / rec_h) & ~1;
    else base_h = base_w * rec_h / rec_w;
    return build_ppa_plan(in_w, in_h, base_w, base_h, rec_w, rec_h, z, true);
}

/* HD Photo snapshot plan (Choice A: fixed max resolution with centered digital zoom upscale). */
inline PpaZoomPlan plan_snapshot_ppa(int in_w, int in_h, int snap_w, int snap_h, bool fullscreen, float zoom)
{
    const float z = quantize_zoom(zoom);
    if (fullscreen) {
        const int sq = std::min(in_w, in_h) & ~15;
        return build_ppa_plan(in_w, in_h, sq, sq, snap_w, snap_h, z, true);
    }
    const int base_w = in_w & ~15;
    const int base_h = in_h & ~15;
    return build_ppa_plan(in_w, in_h, base_w, base_h, snap_w, snap_h, z, true);
}

/* Graceful centered HD resolution ladder if contiguous PSRAM is fragmented (never drops to 360x360). */
inline std::array<Resolution, 3> hd_snapshot_ladder(int in_w, int in_h, bool fullscreen)
{
    if (fullscreen) {
        const int sq = std::min(in_w, in_h) & ~15;
        return {{
            {sq, sq},
            {std::min(sq, 544), std::min(sq, 544)},
            {std::min(sq, 368), std::min(sq, 368)},
        }};
    }
    const int max_w = in_w & ~15;
    const int max_h = in_h & ~15;
    if (max_w >= 1280 && max_h >= 720) {
        return {{
            {1280, 720},
            {960, 544},
            {640, 352},
        }};
    }
    const int mid_w = std::max(320, ((max_w * 3) / 4) & ~15);
    const int mid_h = std::max(192, ((max_h * 3) / 4) & ~15);
    return {{
        {max_w, max_h},
        {mid_w, mid_h},
        {std::min(max_w, 640), std::min(max_h, 352)},
    }};
}

} // namespace camera_zoom_math
