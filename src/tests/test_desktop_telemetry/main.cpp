#include <cassert>
#include <cstdint>
#include <vector>
#include <cmath>
#include "../../shared/brook_appearance.h"
#include "../../shared/brook_taskbar.h"
#include "../../shared/brook_experience_config.h"
#include "../../kernel/src/desktop_pointer_route.h"
#include "../../kernel/src/chrome_material.h"
#include "../../kernel/src/desktop_telemetry.h"
#include "../../shared/boot_splash.h"
int main(){
    brook::DesktopTitleClicks clicks;
    assert(!clicks.Press(7,100,30,0,6));assert(clicks.Press(7,102,31,200,6));
    assert(!clicks.Press(7,100,30,250,6));assert(!clicks.Press(8,100,30,300,6));
    clicks.Reset();assert(!clicks.Press(8,100,30,400,6));
    clicks.Motion(140,30);assert(!clicks.Press(8,100,30,500,6));
    assert(!clicks.Press(8,100,30,1000,6));assert(clicks.Press(8,100,30,1300,6));
    assert(BROOK_TASKBAR_DEFAULT==(BROOK_TASKBAR_CPU|BROOK_TASKBAR_MEMORY|BROOK_TASKBAR_THERMAL));
    for(unsigned mask=0;mask<=BROOK_TASKBAR_ALL;++mask)assert(brook_taskbar_metrics_valid(mask));
    assert(brook_taskbar_metrics_valid(64) && !brook_taskbar_metrics_valid(128) && !brook_taskbar_metrics_valid(0xffffffffu));
    assert(brook_taskbar_metrics_setting(3,"taskbar_metrics=0")==0);
    assert(brook_taskbar_metrics_setting(3,"taskbar_metrics=63\r")==63);
    assert(brook_taskbar_metrics_setting(3,"taskbar_metrics=127")==127);
    for(const char* invalid:{"taskbar_metrics=128","taskbar_metrics=-1","taskbar_metrics=1000","taskbar_metrics=","taskbar_metrics=3junk","theme=1"})
        assert(brook_taskbar_metrics_setting(BROOK_TASKBAR_DEFAULT,invalid)==BROOK_TASKBAR_DEFAULT);
    assert(BROOK_EXPERIENCE_PRO_MODE_DEFAULT==0);
    assert(BROOK_TASKBAR_OP_GET_METRICS==0 && BROOK_TASKBAR_OP_SET_METRICS==1);
    assert(brook_experience_pro_mode_valid(0) && brook_experience_pro_mode_valid(1));
    assert(!brook_experience_pro_mode_valid(2) && !brook_experience_pro_mode_valid(UINT64_MAX));
    assert(brook_experience_ini_section("[Experience]\r"));
    assert(!brook_experience_ini_section("[Experience]suffix") && !brook_experience_ini_section("[Desktop]"));
    int proMode=BROOK_EXPERIENCE_PRO_MODE_DEFAULT;
    assert(brook_experience_pro_mode_setting(proMode,"taskbar_metrics=7")==0);
    proMode=brook_experience_pro_mode_setting(proMode,"technical_details=true");
    assert(proMode==1);
    assert(brook_experience_pro_mode_setting(0,"technical_details \t= 1 \r")==1);
    assert(brook_experience_pro_mode_setting(proMode,"technical_details=false")==0);
    assert(brook_experience_pro_mode_setting(proMode,"technical_details=0")==0);
    for(const char* invalid:{"technical_details=", "technical_details=TRUE",
                             "technical_details=2", "technical_details=-1",
                             "technical_details=truejunk","technical_details=00"})
        assert(brook_experience_pro_mode_setting(proMode,invalid)==0);
    {
        // GPU-source client frames: each new commit of the focused window
        // counts once; retained re-samples, other windows and stale or zero
        // commits do not; a focus change starts afresh.
        brook::DesktopClientFrameFilter f;
        f.Reset(7);
        assert(f.Accept(7,7,1) && !f.Accept(7,7,1) && f.Accept(7,7,2) && !f.Accept(7,7,1));
        assert(!f.Accept(7,8,9) && !f.Accept(7,7,0) && !f.Accept(0,7,3));
        assert(f.Accept(7,7,5));
        f.Reset(8);
        assert(!f.Accept(8,7,6) && f.Accept(8,8,1));
        assert(f.Accept(9,9,1)); // an unseen focus resets implicitly
        brook::DesktopIntervals<> d;brook::DesktopClientFrameFilter g;g.Reset(3);
        uint64_t t=1000;for(uint64_t commit=1;commit<=20;++commit){for(int repeat=0;repeat<3;++repeat){if(g.Accept(3,3,commit))d.Record(t);}t+=20;}
        auto sum=d.Read(t);assert(sum.count==19 && sum.p80==20 && sum.max==20);
    }
    {
        // Taskbar rate: frames in the last two whole seconds, the filling slot left out.
        using brook::DesktopFrameBins;
        DesktopFrameBins bins;
        for (uint64_t t = 10000; t < 13000; t += 20) bins.Record(t, 20);   // 50 per second
        assert(bins.UpdatesPerSecond(13000) == 50);
        for (uint64_t t = 13000; t < 13090; t += 10) bins.Record(t, 10);   // current slot only
        assert(bins.UpdatesPerSecond(13090) == 50);
        assert(bins.UpdatesPerSecond(16000) == 0);                         // went idle
        DesktopFrameBins fast;
        for (uint64_t t = 1000; t < 4000; t += 4) fast.Record(t, 4);       // 250 per second
        assert(fast.UpdatesPerSecond(4000) == 250);
    }
    {
        using brook::DesktopFrameBins;
        DesktopFrameBins bins;
        bins.Record(5000, 16);
        bins.Record(5073, 73);
        bins.Record(5200, 18);
        assert(bins.Column(5200, 97, 100).max == 73);
        assert(bins.Column(5200, 98, 100).max == 0); // preserve an idle gap
        assert(bins.Column(5200, 99, 100).max == 18);
        assert(bins.Column(5200, 9, 10).max == 73); // aggregate, still show the outlier
        assert(bins.Column(6200, 8, 10).max == 73);
        assert(bins.Column(6200, 9, 10).max == 0); // clock advances without frames

        for (const uint64_t renderTick : {10400ULL, 11000ULL}) {
            DesktopFrameBins snapshot;
            snapshot.Capture(bins, 6200, renderTick);
            for (unsigned column = 0; column < DesktopFrameBins::SlotCount; ++column)
                assert(snapshot.Column(renderTick, column, 100).max == bins.Column(6200, column, 100).max);
        }
        DesktopFrameBins early;
        early.Capture(bins, 5100, 50);
        assert(early.Column(50, 99, 100).max == 0);
        early.Capture(bins, 5000, 50);
        assert(early.Column(50, 99, 100).max == 73); // no boot-time underflow

        bins.Record(14999, 23);
        assert(bins.Column(14999, 0, 100).max == 73); // oldest retained slot
        bins.Record(15000, 31);
        assert(bins.Column(15000, 0, 100).max == 0 && bins.Column(15000, 99, 100).max == 31);
        bins.Record(41000, 12); // clear every skipped slot, even across many wraps
        assert(bins.Read(41000).count == 1 && bins.Read(41000).max == 12);

        brook::DesktopIntervals<> fast;
        for (unsigned tick = 10000; tick <= 19000; tick += 10) fast.Record(tick);
        assert(fast.Read(19000).count == 128 && fast.Read(19000).p95 == 10);
        assert(fast.bins.Read(19000).count == 900 && fast.bins.Read(19000).p95 == 10);
        fast.Reset();
        assert(!fast.Read(19000).count && !fast.bins.Read(19000).count);

        brook::DesktopIntervals<> spikes;
        spikes.Record(8200);
        for (unsigned tick = 9000; tick < 9100; tick += 5) spikes.Record(tick);
        spikes.Record(9095); // same completion cannot add a second frame
        spikes.Record(9005); // out-of-order timestamp has no effect
        const auto bucket = spikes.bins.Column(9200, 97, 100);
        assert(bucket.count == 20 && bucket.p80 == 5 && bucket.p95 == 5 && bucket.max == 800);
        assert(bucket.Scale() == DesktopFrameBins::MinimumScaleMs);
        const auto coarse = spikes.bins.Column(9200, 9, 10);
        assert(coarse.count == bucket.count && coarse.p80 == bucket.p80 && coarse.max == bucket.max);
        assert(spikes.bins.Column(18999, 0, 100).max == 800);
        assert(!spikes.bins.Read(19000).count);

        // A column whose percentile consists only of cross-slot intervals.
        DesktopFrameBins slow;
        slow.Record(3200, 300);
        slow.Record(3400, 200);
        slow.Record(3800, 400);
        const auto gaps = slow.Column(3900, 9, 10);
        assert(gaps.count == 3 && gaps.p80 == 400 && gaps.p95 == 400 && gaps.max == 400);
    }
    assert(brook_appearance_valid(BROOK_APPEARANCE_DEFAULT));
    for(unsigned dark:{0u,1u})for(unsigned perf:{0u,1u})for(unsigned opacity:{40u,80u,100u})for(unsigned blur=0;blur<4;++blur){
        auto value=brook_appearance_pack(dark,perf,opacity,blur);assert(brook_appearance_valid(value));
        assert(brook_appearance_opacity(value)==opacity && brook_appearance_blur(value)==blur);
        assert((value&BROOK_APPEARANCE_DARK)==dark);
        auto normal=value&~BROOK_APPEARANCE_PERFORMANCE;
        assert(((value|BROOK_APPEARANCE_PERFORMANCE)&~BROOK_APPEARANCE_PERFORMANCE)==normal);
    }
    for(unsigned invalid:{0u,39u<<8,101u<<8,0xffffffffu,BROOK_APPEARANCE_DEFAULT|4u})assert(!brook_appearance_valid(invalid));
    auto value=brook_appearance_setting(BROOK_APPEARANCE_DEFAULT,"dark=0");assert(!(value&1));
    value=brook_appearance_setting(value,"opacity=100");assert(brook_appearance_opacity(value)==100);
    for(const char* invalid:{"opacity=-1","opacity=300","opacity=40junk","opacity=1000","blur=4","dark=2"})
        assert(brook_appearance_setting(value,invalid)==value);
    value=brook_appearance_setting(value,"blur=0");assert(brook_appearance_blur_strength(value)==0);
    // Opaque foreground stays opaque, even over a 40%-opaque material fill.
    assert(brook::ChromePixelOver(0x6628466f,0xffeeeeee)==0xffeeeeee);
    auto aa=brook::ChromePixelOver(0x6628466f,0x80eeeeee);assert((aa>>24)>0x66 && (aa>>24)<255);
    assert((brook::ChromePixelOver(0x0028466f,0x80eeeeee)>>24)==255);
    // Reference circle rasterization at every supported native UI scale.
    for(unsigned radius:{5u,8u,10u})for(unsigned row=0;row<radius;++row){
        const unsigned inset=brook::ChromeCornerInset(radius,row);
        for(unsigned x=0;x<radius;++x){
            const double dx=radius-(x+0.5),dy=radius-(row+0.5);
            assert((x>=inset)==(dx*dx+dy*dy<=radius*radius));
        }
    }
    // Shadows have a transparent client hole and clean tile edges, with no
    // hidden opaque centre that could darken translucent chrome repeatedly.
    brook::ChromeMaterialCache material;
    for(unsigned scale:{100u,150u,200u}){
        const unsigned radius=(7*scale+50)/100,height=36*scale/100;
        assert(material.Ensure(0x28466f,0x253851,204,height,radius,2*scale/100));
        const auto saved=material.rows[1][0];
        for(unsigned frame=0;frame<120;++frame)
            assert(!material.Ensure(0x28466f,0x253851,204,height,radius,2*scale/100));
        assert(saved==material.rows[1][0]);
        unsigned bands=1;
        for(unsigned row=0;row<radius;row+=(radius+4)/5)++bands;
        assert(bands<=6);
        bool partial=false;
        for(unsigned y=0;y<radius;++y)for(unsigned x=0;x<radius;++x){
            auto coverage=material.top.coverage[y][x];
            assert(coverage==material.top.coverage[x][y]);
            assert(material.top.inner[y][x]<=coverage);
            partial|=coverage>0&&coverage<255;
            const auto pixel=brook::ChromeMaskedRim(0xcc28466f,coverage,material.top.inner[y][x],0xe6ddeeff);
            if(!coverage)assert(pixel==0);
            assert((pixel>>24)<=coverage);
        }
        assert(partial);
    }
    assert(material.Ensure(0xd4e3f5,0xd0d9e4,102,72,14,4));
    assert((material.rows[1][0]>>24)==102);
    assert(brook::ChromeMaskedRim(0xcc28466f,255,255,0xffffffff)==0xcc28466f);
    assert(brook::ChromeMaskedRim(0xcc28466f,255,0,0xe6ddeeff)==0xe6ddeeff);
    for(unsigned y=0;y<64;++y)for(unsigned x=0;x<64;++x){
        const auto alpha=brook::ChromeShadowPixel(x,y)>>24;
        if(x>=21&&x<43&&y>=16&&y<48)assert(alpha==0);
        if(x==0||y==0||x==63||y==63)assert(alpha==0);
    }
    brook::DesktopIntervals<> h;uint64_t now=1;h.Record(now);
    for(unsigned i=1;i<=100;++i){now+=i;h.Record(now);}
    auto s=h.Read(now);assert(s.count==100 && s.p80==80 && s.p95==95 && s.max==100);
    assert(h.Read(now+10001).count==0);
    h.Reset();assert(h.Read(now).count==0 && h.last==0);
    brook::DesktopIntervals<4> small;small.Record(1);
    for(unsigned i=1;i<=7;++i)small.Record(i*10+1);
    assert(small.count==4 && small.Read(71).p95==10);
    // Splash clips every logo/bar/glyph store, including tiny fallback modes.
    const uint32_t logo[4]={0x112233,0xaabbcc,0x4488cc,0};
    for(unsigned w:{1u,16u,80u})for(unsigned height:{1u,12u,80u}) {
        unsigned stride=w+3;std::vector<uint32_t> fb(stride*height+2,0xdeadbeef);
        brook::DrawBootSplash(fb.data()+1,w,height,stride,logo,2,2,255);
        assert(fb.front()==0xdeadbeef && fb.back()==0xdeadbeef);
        for(unsigned y=0;y<height;++y)for(unsigned x=w;x<stride;++x)assert(fb[1+y*stride+x]==0xdeadbeef);
    }
    std::vector<uint32_t> fb(80*80);brook::DrawBootSplash(fb.data(),80,80,80,logo,2,2,0,true,true);
    assert(fb[26*80+39]==0x332211);
}
