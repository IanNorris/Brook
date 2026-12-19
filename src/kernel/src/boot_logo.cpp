#include "boot_logo.h"
#include "brook_boot_logo_data.h"
#include "boot_activity.h"
#include "boot_splash.h"
#include "boot_status_text.h"
#include "apic.h"
#include "compositor.h"
#include "font_atlas.h"
#include "spinlock.h"
#include "tty.h"
#include "serial.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "debug_overlay.h"
#include "kprintf.h"
#include "process.h"
#include "recovery_gop_log.h"
#include "scheduler.h"
#endif
namespace brook {
static bool active=true;
// Splash state, shared by the boot thread, disk-check workers and the
// compositor (which repaints the splash on every output: BootLogoRender).
// Snapshotted under the lock; drawing happens outside it.
static SpinLock g_splashLock;
static uint8_t progress=5;
static char statusLine[80]="Starting kernel";
static uint64_t g_stageStartMs=0;
static BootActivityBoard g_activities;
static uint64_t g_splashGeneration=1;

namespace {
struct SplashSnapshot { uint8_t percent; BootSplashLines lines; uint64_t generation; };
SplashSnapshot Snapshot(uint64_t nowMs)
{
    SplashSnapshot s{};
    SpinLockAcquire(&g_splashLock);
    s.percent=progress;
    BootComposeSplashLines(g_activities,statusLine,g_stageStartMs,nowMs,s.lines);
    s.generation=g_splashGeneration;
    SpinLockRelease(&g_splashLock);
    return s;
}
void SetStatusLocked(const char* status)
{
    unsigned n=0;
    while(status[n]&&n+1<sizeof(statusLine)){statusLine[n]=status[n];++n;}
    statusLine[n]=0;
}
}

// One centred status line under the bar (replacing the loader's percentage
// digits): Hack glyphs from the kernel atlas, 2x on 4K-class screens.
static void DrawBootLine(uint32_t* pixels,uint32_t width,uint32_t height,uint32_t stride,
                         const char* begin,const char* end,uint32_t top,int32_t pen,uint32_t scale,
                         uint32_t colour=0xb8c9df)
{
    const FontAtlas& font=g_fontAtlas;
    const int32_t baseline=int32_t(top+4)+font.ascent*int32_t(scale);
    const uint32_t cr=(colour>>16)&255,cg=(colour>>8)&255,cb=colour&255;
    for(const char* c=begin;c!=end && pen<int32_t(width);++c){
        const uint32_t i=uint32_t(uint8_t(*c))-font.firstChar;
        if(i>=font.glyphCount)continue;
        const GlyphInfo& g=font.glyphs[i];
        for(int32_t gy=g.atlasY0;gy<g.atlasY1;++gy)for(int32_t gx=g.atlasX0;gx<g.atlasX1;++gx){
            const uint32_t cover=font.pixels[uint64_t(gy)*font.atlasWidth+uint32_t(gx)];
            if(!cover)continue;
            const uint32_t r=cr*cover/255,gr=cg*cover/255,b=cb*cover/255,color=(r<<16)|(gr<<8)|b;
            for(uint32_t sy=0;sy<scale;++sy)for(uint32_t sx=0;sx<scale;++sx){
                const int32_t px=pen+(g.bearingX+(gx-g.atlasX0))*int32_t(scale)+int32_t(sx);
                const int32_t py=baseline-(g.bearingY-(gy-g.atlasY0))*int32_t(scale)+int32_t(sy);
                if(px>=0&&py>=0&&uint32_t(px)<width&&uint32_t(py)<height)pixels[uint64_t(py)*stride+uint32_t(px)]=color;
            }
        }
        pen+=g.advance*int32_t(scale);
    }
}

static void DrawCentredLine(uint32_t* pixels,uint32_t width,uint32_t height,uint32_t stride,
                            const char* text,uint32_t top,uint32_t scale,uint32_t colour)
{
    const FontAtlas& font=g_fontAtlas;
    uint32_t textWidth=0;
    const char* end=text;
    for(;*end;++end){
        const uint32_t i=uint32_t(uint8_t(*end))-font.firstChar;
        if(i<font.glyphCount)textWidth+=uint32_t(font.glyphs[i].advance)*scale;
    }
    const int32_t pen=int32_t(width>textWidth?(width-textWidth)/2:0);
    DrawBootLine(pixels,width,height,stride,text,end,top,pen,scale,colour);
}

// The headline (the stage, or the recovery notice) and the dimmer detail line
// (running disk checks and their elapsed time). Returns the rows it owns.
static BootStatusRows DrawStatusLines(uint32_t* pixels,uint32_t width,uint32_t height,uint32_t stride,
                                      const BootSplashLines& lines)
{
    const auto bar=BootSplashBarRect(width,height,g_bootLogoWidth,g_bootLogoHeight);
    const auto rows=BootStatusLayout(width,height,bar.y,uint32_t(g_fontAtlas.lineHeight));
    for(uint32_t y=rows.top;y<rows.top+rows.rows;++y)for(uint32_t x=0;x<width;++x)pixels[uint64_t(y)*stride+x]=0;
    DrawCentredLine(pixels,width,height,stride,lines.headline,rows.headlineTop,rows.scale,0xb8c9df);
    if(lines.detail[0])DrawCentredLine(pixels,width,height,stride,lines.detail,rows.detailTop,rows.scale,0x7d8ba0);
    return rows;
}

#if defined(BROOK_GENERIC_INSTALL)
namespace {
struct LogText { const char* bytes; uint32_t count; };

void DrawRecoveryLog(uint32_t* pixels, uint32_t width, uint32_t height, uint32_t stride, void* context)
{
    constexpr char title[] = "Brook Recovery | Kernel log";
    const auto& log = *static_cast<const LogText*>(context);
    const uint32_t scale = width >= 2560 ? 2 : 1;
    const uint32_t lineHeight = static_cast<uint32_t>(g_fontAtlas.lineHeight) * scale + 8;
    const uint32_t available = height / lineHeight;
    if (!available) return;
    const uint32_t visible = available > 13 ? 12 : available - 1;
    const uint32_t top = height - (visible + 1) * lineHeight;
    for (uint32_t y = top; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) pixels[uint64_t(y)*stride+x] = 0;
    DrawBootLine(pixels, width, height, stride, title, title + sizeof(title) - 1, top, 12, scale);
    uint32_t start = log.count, lines = 0;
    while (start && lines < visible) {
        --start;
        while (start && log.bytes[start - 1] != '\n') --start;
        ++lines;
    }
    uint32_t row = top + lineHeight;
    while (start < log.count) {
        uint32_t end = start;
        while (end < log.count && log.bytes[end] != '\n') ++end;
        DrawBootLine(pixels, width, height, stride, log.bytes + start, log.bytes + end, row, 12, scale);
        start = end + 1;
        row += lineHeight;
    }
}

RecoveryGopLog recoveryGopLog;

void RedrawRecoveryLog()
{
    recoveryGopLog.Update(DebugOverlayTryPanicSnapshot, [](const char* bytes, uint32_t count) {
        LogText text{bytes, count};
        return TtyTryDrawFramebuffer(DrawRecoveryLog, &text);
    });
}

void RecoveryLogThread(void*)
{
    for (;;) {
        SchedulerSleepMs(250);
        RedrawRecoveryLog();
    }
}
}

void BootLogoStartRecoveryLog()
{
    BootLogoFinish();
    if (!TtyReady()) return;
    RedrawRecoveryLog();
    if (auto* thread = KernelThreadCreate("recovery_klog", RecoveryLogThread, nullptr))
        SchedulerAddProcess(thread);
    else SerialPuts("Recovery: could not start GOP kernel log worker\n");
}
#endif

static void DrawSplash(uint32_t* pixels,uint32_t width,uint32_t height,uint32_t stride,
                       const SplashSnapshot& snap,bool full)
{
    DrawBootSplash(pixels,width,height,stride,g_bootLogoData,g_bootLogoWidth,g_bootLogoHeight,snap.percent,full);
    DrawStatusLines(pixels,width,height,stride,snap.lines);
}

static void Redraw()
{
    SplashSnapshot snap=Snapshot(ApicTickCount());
    TtyTryDrawFramebuffer([](uint32_t* pixels, uint32_t width, uint32_t height, uint32_t stride, void* arg) {
        DrawSplash(pixels,width,height,stride,*static_cast<SplashSnapshot*>(arg),true);
    }, &snap);
    // The compositor repaints its own (possibly multi-output) back buffer.
    CompositorWake();
}

static void SetProgress(uint8_t percent,const char* status)
{
    SpinLockAcquire(&g_splashLock);
    if(percent>100)percent=100;
    if(percent<progress)percent=progress;
    progress=percent;
    if(status){
        // A new stage text restarts the stage's elapsed time.
        unsigned n=0;
        while(status[n] && n+1<sizeof(statusLine) && statusLine[n]==status[n])++n;
        const bool same=statusLine[n]==(n+1<sizeof(statusLine)?status[n]:0);
        if(!same){SetStatusLocked(status);g_stageStartMs=ApicTickCount();}
    }
    ++g_splashGeneration;
    SpinLockRelease(&g_splashLock);
}

void BootLogoInit(){active=true;TtySuppressDisplay(true);BootLogoProgress(progress,"Kernel");}
void BootLogoProgress(uint8_t percent,const char* text){
    if(!active)return;
    SetProgress(percent,BootStatusText(text));
    Redraw();
    SerialPrintf("BOOT: %u%% %s\n",progress,text?text:"");
}
void BootLogoStatus(uint8_t percent,const char* status){
    if(!active || !status)return;
    SetProgress(percent,status);
    Redraw();
}
int BootLogoActivityBegin(const char* text,bool recovery){
    SpinLockAcquire(&g_splashLock);
    const int id=g_activities.Begin(text,recovery,ApicTickCount());
    ++g_splashGeneration;
    SpinLockRelease(&g_splashLock);
    SerialPrintf("BOOT: activity %s%s\n",text?text:"",recovery?" (recovery)":"");
    if(active)Redraw();
    return id;
}
void BootLogoActivityUpdate(int id,const char* text){
    SpinLockAcquire(&g_splashLock);
    g_activities.Update(id,text);
    ++g_splashGeneration;
    SpinLockRelease(&g_splashLock);
    if(active)Redraw();
}
void BootLogoActivityEnd(int id){
    SpinLockAcquire(&g_splashLock);
    g_activities.End(id);
    ++g_splashGeneration;
    SpinLockRelease(&g_splashLock);
    if(active)Redraw();
}
uint64_t BootLogoDisplayKey(uint64_t nowMs){
    const SplashSnapshot snap=Snapshot(nowMs);
    // The running time changes the text once a second.
    return snap.generation*100000+(snap.lines.ticking?nowMs/1000%100000:0);
}
BootLogoRows BootLogoRender(uint32_t* pixels,uint32_t width,uint32_t height,uint32_t stride,bool full,uint64_t nowMs){
    if(!pixels||!width||!height||stride<width)return {};
    const SplashSnapshot snap=Snapshot(nowMs);
    DrawSplash(pixels,width,height,stride,snap,full);
    if(full)return {0,height};
    const auto bar=BootSplashBarRect(width,height,g_bootLogoWidth,g_bootLogoHeight);
    const auto rows=BootStatusLayout(width,height,bar.y,uint32_t(g_fontAtlas.lineHeight));
    const uint32_t bottom=rows.top+rows.rows>bar.y+30?rows.top+rows.rows:bar.y+30;
    return {bar.y<height?bar.y:height,bottom<height?bottom:height};
}
void BootLogoError(uint8_t,const char* text){active=false;TtySuppressDisplay(false);SerialPrintf("BOOT ERROR: %s\n",text?text:"");}
void BootLogoClear(){active=false;TtySuppressDisplay(false);TtyClear();}
void BootLogoFinish(){active=false;}
bool BootLogoActive(){return active;}
}
