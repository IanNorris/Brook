#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include "chrome_shell_wire.h"
#include "debug_pairing.h"
#include "debug_pairing_desktop.h"
#include "input.h"
#include "sync/kmutex.h"
#include "../test_chrome_goldens/png.h"

namespace {

using namespace brook;
using namespace brook::debug_pairing;

LocalStatus backend{LocalState::Off,0,1,0,{}};
uint64_t clockMs=10000, sequence=100;
unsigned mutations=0, privateReads=0;
bool locked=false;
DesktopRect privacy{};
constexpr char DemoQr[]="BROOK-VISUAL-SPECIMEN-ONLY-NOT-A-PAIRING-CODE";
constexpr char DemoWords[]="sample words cannot pair this device";
constexpr uint32_t Width=1000, Height=760;

InputEvent Key(uint8_t scan, InputOrigin origin, uint64_t seq, bool up=false)
{
    InputEvent e{};
    e.type=up ? InputEventType::KeyRelease : InputEventType::KeyPress;
    e.scanCode=scan;
    e.origin=origin;
    e.sequence=seq;
    return e;
}

PairingSheetLayout Frame()
{
    return DebugPairingFrame(Width,Height,0,0,DesktopMetric100,clockMs);
}

void VerifyLocalBoundary()
{
    const auto state=DebugPairingUiStatus();
    assert(state.state==BROOK_DEBUG_PAIRING_OFF && !state.operator_count);
    assert(!DebugPairingTray().enabled && !privateReads);
    BrookDebugPairingUiRequest request{BROOK_DEBUG_PAIRING_UI_VERSION,
        BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR,0,0,state.generation};
    assert(DebugPairingOpen(request)==0 && !mutations);
    assert(Frame().panel.w>0 && !mutations && !privacy.w);
    assert(DebugPairingHandleInput(Key(0x1c,InputOrigin::Synthetic,++sequence),false,0,0));
    assert(DebugPairingHandleInput(Key(0x1c,InputOrigin::LocalDevice,1),true,0,0));
    assert(!mutations && !privateReads);
    assert(DebugPairingHandleInput(Key(0x0f,InputOrigin::LocalDevice,++sequence),true,0,0));
    assert(DebugPairingHandleInput(Key(0x1c,InputOrigin::LocalDevice,++sequence),true,0,0));
    assert(mutations==1 && privateReads==1 && privacy.w>0);
    const auto layout=Frame();
    assert(layout.qr.w>=280 && layout.module>0);
    assert(DebugPairingTray().enabled && DebugPairingTray().code && !DebugPairingTray().operators);
    assert(DebugPairingUiStatus().state==BROOK_DEBUG_PAIRING_CODE);
    assert(DebugPairingHandleInput(Key(0x1c,InputOrigin::LocalDevice,++sequence,true),true,0,0));
    assert(DebugPairingHandleInput(Key(0x01,InputOrigin::Synthetic,++sequence),false,0,0));
    assert(mutations==1);
    assert(DebugPairingHandleInput(Key(0x01,InputOrigin::LocalDevice,++sequence),true,0,0));
    assert(mutations==2 && !privacy.w && !DebugPairingTray().code && DebugPairingTray().enabled);

    locked=true;
    request.generation=backend.stateGeneration;
    assert(DebugPairingOpen(request)<0);
    locked=false;
    assert(DebugPairingOpen(request)==0);
    DebugPairingDesktopLocked();
    assert(!Frame().panel.w && mutations==2);

    backend.state=LocalState::Paired;
    backend.operatorCount=1;
    std::memset(backend.operators[0].fingerprint,'a',64);
    const auto paired=DebugPairingUiStatus();
    assert(paired.operator_count==1 && paired.fingerprint[0][64]=='\0');
    const auto tray=DebugPairingTray();
    assert(tray.enabled && !tray.code && tray.operators==1);
    request.action=BROOK_DEBUG_PAIRING_REMOVE;
    request.generation=backend.stateGeneration;
    assert(DebugPairingOpen(request)==0 && Frame().panel.w);
    ++backend.stateGeneration;
    assert(DebugPairingHandleInput(Key(0x0f,InputOrigin::LocalDevice,++sequence),true,0,0));
    assert(DebugPairingHandleInput(Key(0x1c,InputOrigin::LocalDevice,++sequence),true,0,0));
    assert(mutations==2 && backend.operatorCount==1);
}

BrookThemePalette Palette()
{
    BrookThemePalette palette{};
    BrookHueTokens hue{};
    brook_hue_derive_selection(brook_selection_make(BROOK_THEME_OPAQUE,BROOK_MODE_DARK,BROOK_HUE_BLUE,0),
                              &hue);
    brook_theme_build_palette(&hue,BROOK_THEME_OPAQUE,1,&palette);
    return palette;
}

} // namespace

namespace brook {
void KMutexLock(KMutex*) {}
void KMutexUnlock(KMutex*) {}
bool SessionLocked() { return locked; }
bool WmIsActive() { return true; }
uint64_t ApicTickCount() { return clockMs; }
uint64_t InputLatestSequence() { return sequence; }
void CompositorMarkDirty() {}
extern "C" void CompositorWake() {}
void WmSetPairingCaptureMask(DesktopRect rect) { privacy=rect; }

namespace debug_pairing {
LocalStatus ReadStatus() { return backend; }
bool ReadLocalView(LocalView& out)
{
    if (backend.state!=LocalState::CodeVisible) return false;
    assert(privacy.w>0);
    ++privateReads;
    out.stateGeneration=backend.stateGeneration;
    out.codeGeneration=backend.stateGeneration;
    out.expiryMs=backend.expiryMs;
    std::strcpy(out.address,"192.0.2.12:1234");
    std::strcpy(out.fingerprint,"0123456701234567012345670123456701234567012345670123456701234567");
    std::strcpy(out.words,DemoWords);
    std::strcpy(out.qr,DemoQr);
    return true;
}
int ApplyLocalAction(const ActionTarget& target)
{
    if (target.stateGeneration!=backend.stateGeneration) return -116;
    ++mutations;
    ++backend.stateGeneration;
    if (target.action==LocalAction::Dismiss) backend.state=LocalState::Ready;
    else { backend.state=LocalState::CodeVisible;backend.expiryMs=clockMs+600000; }
    return 0;
}
} // namespace debug_pairing
#if defined(BROOK_PAIRING_TEST_FONTS)
extern const FontAtlas g_chromeFace0Px11,g_chromeFace0Px12,g_chromeFace0Px13,
    g_chromeFace0Px15,g_chromeFace0Px20,g_chromeIconPx16;
#endif
} // namespace brook

int main(int argc,char** argv)
{
    static_assert(ShellServiceVersion==32);
    static_assert(sizeof(BrookDebugPairingUiStatus)==160);
    static_assert(sizeof(BrookDebugPairingUiRequest)==24);
    VerifyLocalBoundary();

    PairingQr qr{};
    assert(qr.Encode(reinterpret_cast<const uint8_t*>(DemoQr),sizeof(DemoQr)-1));
    for (const auto* scale : {&DesktopMetric100,&DesktopMetric150,&DesktopMetric200}) {
        const auto layout=LayoutPairingSheet(2200,1700,*scale,qr.Modules());
        assert(layout.qr.w>=scale->pixels(280));
        assert(layout.qr.w==layout.module*int(qr.Modules()+8));
        assert(layout.panel.x==(2200-layout.panel.w)/2);
        assert(layout.panel.y==(1700-layout.panel.h)/2);
        assert(!layout.secondary.contains(layout.primary.x,layout.primary.y));
    }
    assert(!LayoutPairingSheet(300,200,DesktopMetric100,qr.Modules()).panel.w);
    assert(!LayoutPairingSheet(2200,1700,DesktopMetric100,22).panel.w);
    assert(PairingCountdownSeconds(1001,1000)==1);
    assert(PairingCountdownSeconds(1000,1000)==0);
    char timer[24];
    PairingCountdownText(timer,581);assert(!std::strcmp(timer,"Expires in 9:41"));
    PairingCountdownText(timer,600);assert(!std::strcmp(timer,"Expires in 10:00"));

#if defined(BROOK_PAIRING_TEST_FONTS)
    const ChromeFontSet fonts{{&g_chromeFace0Px13,&g_chromeFace0Px12,&g_chromeFace0Px11,
        &g_chromeFace0Px13,&g_chromeFace0Px15,&g_chromeFace0Px20,&g_chromeFace0Px11,&g_chromeIconPx16}};
#else
    const FontAtlas dummy{};
    const ChromeFontSet fonts{{&dummy,&dummy,&dummy,&dummy,&dummy,&dummy,&dummy,&dummy}};
#endif
    const ChromeStyle style{Palette(),&DesktopMetric100,&fonts,false,255,nullptr};
    const auto layout=LayoutPairingSheet(Width,Height,DesktopMetric100,qr.Modules());
    std::vector<uint32_t> pixels(Width*Height,0xff373645u);
    const PairingSheetPaint specimen{"Pair with Mission Control","",DemoWords,"192.0.2.12:1234",
                                 "01234567","New code","Cancel",581,true};
    DrawPairingSheet(layout,specimen,&qr,style,{pixels.data(),Width,Width,Height});
    const auto pix=[&](int x,int y){ return pixels[unsigned(y)*Width+unsigned(x)]; };
    assert(pix(layout.qr.x,layout.qr.y)==0xffffffffu);
    const int margin=layout.module*4;
    for (int y=0;y<margin;++y)
        for(int x=0;x<layout.qr.w;++x) {
            assert(pix(layout.qr.x+x,layout.qr.y+y)==0xffffffffu);
            assert(pix(layout.qr.x+x,layout.qr.y+layout.qr.h-1-y)==0xffffffffu);
            assert(pix(layout.qr.x+y,layout.qr.y+x)==0xffffffffu);
            assert(pix(layout.qr.x+layout.qr.w-1-y,layout.qr.y+x)==0xffffffffu);
        }
    assert(pix(layout.qr.x+margin,layout.qr.y+margin)==0xff000000u);
    assert(!qr.Dark(qr.Modules(),0));
    qr.Clear();assert(!qr.Modules());

    CalendarClock clock{};
    const auto off=ChromeTaskbarLayoutFor(style,Width,Height,clock,false,0,nullptr,0,-1);
    const auto on=ChromeTaskbarLayoutFor(style,Width,Height,clock,false,0,nullptr,0,-1,
                                        nullptr,false,nullptr,0,false,false,true);
    assert(!off.pairing.w && on.pairing.w>0);
    ChromeListStorage<512,4096> storage{};
    auto list=ChromeListOn(storage);
    const auto hasInk=[&](uint32_t color) {
        for (uint32_t i=0;i<list.Count();++i) {
            const auto& c=list.At(i);
            if (c.op==ChromeOp::Fill && on.pairing.contains(c.x,c.y) && c.color==(color|0xff000000u))
                return true;
        }
        return false;
    };
    ChromeTaskbarModel bar{};
    bar.layout=&on;
    ChromeBuildTaskbar(bar,style,list);
    assert(!list.Overflowed() && hasInk(style.P().secondaryText));
    list.Clear();
    bar.pairingCode=true;
    ChromeBuildTaskbar(bar,style,list);
    assert(!list.Overflowed() && hasInk(style.P().accent));
    if (argc==2) {
        // The presentation specimen contains only a fixed, unusable QR payload.
        ChromeRenderString({pixels.data(),Width,Width,Height},style.Font(ChromeFont::Hero),
            18,18,"DUMMY VISUAL SPECIMEN - CANNOT PAIR",0xffffffffu);
        const auto png=chrome_png::EncodeRgb(pixels.data(),Width,Height);
        auto* file=std::fopen(argv[1],"wb");
        assert(file && std::fwrite(png.data(),1,png.size(),file)==png.size());
        assert(std::fclose(file)==0);
    }
    std::puts("DEBUG_PAIRING_DESKTOP_PASS");
}
