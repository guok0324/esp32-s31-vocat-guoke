// Build as C++17 or newer. Synthetic detail patterns only, no user media.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../brookesia-s31/examples/agent/chatbot/main/modules/media_resample.hpp"
#include "../brookesia-s31/examples/agent/chatbot/main/modules/camera_zoom_math.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace media_resample;

int main()
{
    const auto plan = camera_zoom_math::plan_snapshot_ppa(1280, 720, 1280, 720, false, 1.f);
    assert(plan.valid && plan.block_w == 1280 && plan.block_h == 720 && plan.scale_n == 16);
    const auto base = fit(1280, 720, 360, 360);
    assert(base.w == 360 && base.h == 202 && (360 - base.h) / 2 == 79);
    const int scale = int(fill_zoom(base.w, base.h) * 256);
    assert(scale * base.h / 256 == 360 && scale * base.w / 256 == 642);
    assert(int(fill_zoom(270, 360) * 256) * 270 / 256 >= 360);

    for (const auto dims : {Size{1280,720},Size{720,720},Size{721,403},Size{511,901},
                            Size{2560,1920},Size{360,202},Size{64,64},Size{1,901}}) {
        const int stride = dims.w + 7;
        std::vector<uint16_t> src(stride * dims.h, 0xf800);
        for (int y = 0; y < dims.h; ++y) std::fill_n(src.data()+y*stride, dims.w, 0x2fa7);
        for (const auto edge : {360,642,900}) {
            const auto out = fit(dims.w, dims.h, edge, edge);
            std::vector<uint16_t> pixels(out.w*out.h+2, 0xbeef);
            photo(src.data(),dims.w,dims.h,stride,pixels.data()+1,out.w,out.h);
            for (int i=1; i<=out.w*out.h; ++i) assert(pixels[i] == 0x2fa7);
            assert(pixels.front()==0xbeef && pixels.back()==0xbeef);
        }
    }
    // Fine black/white detail should average to grey, never beat into thick stripes.
    std::vector<uint16_t> src(1280*720), out(360*360);
    for(int y=0;y<720;++y) for(int x=0;x<1280;++x) src[y*1280+x]=((x+y)&1)?0xffff:0;
    photo(src.data(),1280,720,1280,out.data(),360,202);
    for(int i=0;i<360*202;++i) assert(std::abs(int((out[i]>>5)&63)-32)<=2);
    photo(src.data(),720,720,1280,out.data(),360,360);
    for(auto px:out) assert(px==0x8410);
    video(src.data(),1280,720,720,out.data(),360,360);
    for(auto px:out) assert(px==0x8410);
    for(int y=0;y<720;++y) for(int x=0;x<1280;++x) src[y*1280+x] = (x & 1) ? 0 : 0xffff;
    photo(src.data(),1280,720,1280,out.data(),360,202);
    const int fit_range = (*std::max_element(out.begin(),out.begin()+360) >> 11) - (*std::min_element(out.begin(),out.begin()+360) >> 11);
    std::vector<uint16_t> zoom(642*361);
    photo(src.data(),1280,720,1280,zoom.data(),642,361);
    assert(fit_range <= 5);
    // With a wider stripe pattern, re-reading from the original recovers more contrast.
    for(int y=0;y<720;++y) for(int x=0;x<1280;++x) src[y*1280+x] = (x & 2) ? 0 : 0xffff;
    photo(src.data(),1280,720,1280,zoom.data(),642,361);
    photo(src.data(),1280,720,1280,out.data(),360,202);
    auto contrast=[](const auto &p,int w) {
        int sum=0;
        for(int i=0;i<w;++i) sum += std::abs(int(p[i]>>11)*2-31);
        return sum/w;
    };
    assert(contrast(zoom,642) > 3*contrast(out,360));
    for(const auto dim : {352,360,512,640,720,960,1280,1920}) {
        for (int n : {202,256,352,360}) {
            for(int i=0;i<n;++i) {
                const auto t=tap(i,n,3,dim);
                assert(t.first>=3 && t.first+1<dim+3 && t.nearest()<dim+3 && t.frac<=256);
            }
        }
    }
    const uint8_t top[]={0,255}, bottom[]={255,0};
    assert(luma(top,bottom,Tap{0,128},128)==128);
    assert(luma(top,bottom,Tap{0,256},0)==255);
    assert(luma(top,bottom,Tap{0,256},256)==0);
    puts("OK sensor plan, 360x202 centred, 642x360 zoom, margins, strides, alias suppression, luma and RGB565");
}
