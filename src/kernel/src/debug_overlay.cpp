#include "debug_jobs.h"
#include "apic.h"
// debug_overlay.cpp — Kernel console: ring buffer + WM window + TCP debug server.
//
// A kernel thread owns a VFB and renders the last N lines of kernel log
// output into it. The compositor treats it as a regular window.
// A second kernel thread streams the ring buffer over TCP on port 1234.

#include "debug_overlay.h"
#include "console_viewport.h"
#include "font_atlas.h"
#include "spinlock.h"
#include "process.h"
#include "scheduler.h"
#include "compositor.h"
#include "window.h"
#include "serial.h"
#include "net.h"
#include "debug_presence.h"
#include "bridge_reply.h"
#include "debug_local_policy.h"
#include "debug_bridge_v3.h"
#include "debug_bridge_ro_policy.h"
#include "klog.h"
#include "kprintf.h"
#include "string.h"
#include "tty.h"
#include "input.h"

namespace brook {

// --- Ring buffer -----------------------------------------------------------

static constexpr uint32_t RING_LINES  = 4096;   // total lines kept
static constexpr uint32_t RING_COLS   = 160;   // max chars per line

static char     g_ring[RING_LINES][RING_COLS + 1];
static uint32_t g_writeHead  = 0;   // next line index to write
static uint32_t g_totalLines = 0;   // total lines ever written
static uint32_t g_readHead   = 0;   // consumer read cursor (line index)
static uint32_t g_curCol     = 0;   // current column in partial line
static SpinLock g_ringLock;

void DebugOverlayInit()
{
    for (uint32_t i = 0; i < RING_LINES; i++)
        g_ring[i][0] = '\0';
    g_writeHead = 0;
    g_totalLines = 0;
    g_readHead = 0;
    g_curCol = 0;
}

// Finish the current partial line and advance the write head.
static void FinishLine()
{
    g_ring[g_writeHead][g_curCol] = '\0';
    g_writeHead = (g_writeHead + 1) % RING_LINES;
    g_totalLines++;
    g_curCol = 0;
    // Pre-clear next line
    g_ring[g_writeHead][0] = '\0';
}

void DebugOverlayPuts(const char* text)
{
    if (!text) return;

    SpinLockAcquire(&g_ringLock);

    for (const char* p = text; *p; ++p)
    {
        if (*p == '\n')
        {
            FinishLine();
            continue;
        }
        if (g_curCol < RING_COLS)
            g_ring[g_writeHead][g_curCol++] = *p;
    }

    SpinLockRelease(&g_ringLock);
}

uint32_t DebugOverlayRead(char* out, uint32_t maxLines, uint32_t lineLen)
{
    SpinLockAcquire(&g_ringLock);

    // How many completed lines are available since last read?
    uint32_t available = g_totalLines - g_readHead;
    if (available > RING_LINES-1) available = RING_LINES-1; // wrapped

    uint32_t count = (available < maxLines) ? available : maxLines;

    // Start reading from the oldest unread line
    uint32_t startIdx;
    if (g_totalLines <= RING_LINES-1)
        startIdx = g_readHead;
    else
    {
        // Ring has wrapped — oldest available is at g_writeHead
        uint32_t oldest = g_totalLines - (RING_LINES-1);
        if (g_readHead < oldest) g_readHead = oldest;
        startIdx = g_readHead;
    }

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t ringIdx = (startIdx + i) % RING_LINES;
        char* dst = out + i * lineLen;
        const char* src = g_ring[ringIdx];
        uint32_t j = 0;
        while (j < lineLen - 1 && src[j]) { dst[j] = src[j]; j++; }
        dst[j] = '\0';
    }

    g_readHead = startIdx + count;

    SpinLockRelease(&g_ringLock);
    return count;
}

uint32_t DebugOverlayTotalLines()
{
    return g_totalLines;
}

uint32_t DebugOverlayReadFrom(uint32_t* cursor, char* out, uint32_t maxLines, uint32_t lineLen)
{
    SpinLockAcquire(&g_ringLock);

    uint32_t available = g_totalLines - *cursor;
    if (available > RING_LINES-1) available = RING_LINES-1;

    uint32_t count = (available < maxLines) ? available : maxLines;

    uint32_t startIdx;
    if (g_totalLines <= RING_LINES-1)
        startIdx = *cursor;
    else
    {
        uint32_t oldest = g_totalLines - (RING_LINES-1);
        if (*cursor < oldest) *cursor = oldest;
        startIdx = *cursor;
    }

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t ringIdx = (startIdx + i) % RING_LINES;
        char* dst = out + i * lineLen;
        const char* src = g_ring[ringIdx];
        uint32_t j = 0;
        while (j < lineLen - 1 && src[j]) { dst[j] = src[j]; j++; }
        dst[j] = '\0';
    }

    *cursor = startIdx + count;

    SpinLockRelease(&g_ringLock);
    return count;
}

static int ReadRange(uint32_t* cursor,char* out,uint32_t maxLines,uint32_t lineLen,
                     uint32_t* total,uint32_t* skipped,bool nonblocking)
{
    if(!cursor || !out || !total || !skipped || !maxLines || lineLen<2)return -22;
    if(nonblocking) {
        if(!SpinLockTryAcquire(&g_ringLock))return -16;
    } else SpinLockAcquire(&g_ringLock);
    *total=g_totalLines;*skipped=0;
    if(*cursor>*total){SpinLockRelease(&g_ringLock);return -22;}
    const auto oldest=*total>RING_LINES-1?*total-(RING_LINES-1):0;
    if(*cursor<oldest){*skipped=oldest-*cursor;*cursor=oldest;}
    auto count=*total-*cursor;if(count>maxLines)count=maxLines;
    for(uint32_t i=0;i<count;++i){
        const char* src=g_ring[(*cursor+i)%RING_LINES];char* dst=out+i*lineLen;
        uint32_t j=0;while(j<lineLen-1 && src[j]){dst[j]=src[j];++j;}dst[j]=0;
    }
    *cursor+=count;
    SpinLockRelease(&g_ringLock);return count;
}

int DebugOverlayReadRange(uint32_t* cursor,char* out,uint32_t maxLines,uint32_t lineLen,
                          uint32_t* total,uint32_t* skipped)
{
    return ReadRange(cursor,out,maxLines,lineLen,total,skipped,false);
}

int DebugOverlayTryReadRange(uint32_t* cursor,char* out,uint32_t maxLines,uint32_t lineLen,
                             uint32_t* total,uint32_t* skipped)
{
    return ReadRange(cursor,out,maxLines,lineLen,total,skipped,true);
}

int DebugOverlayTryPanicSnapshot(char* out,uint32_t capacity)
{
    if(!out || !capacity)return -22;
    if(!SpinLockTryAcquire(&g_ringLock))return -16;
    const uint32_t available=g_totalLines<RING_LINES-1?g_totalLines:RING_LINES-1;
    uint32_t selected=0,bytes=0;
    while(selected<available) {
        const uint32_t index=(g_writeHead+RING_LINES-1-selected)%RING_LINES;
        uint32_t length=0;
        while(length<RING_COLS && g_ring[index][length])++length;
        if(length+1>capacity-bytes)break;
        bytes+=length+1;++selected;
    }
    uint32_t pos=0;
    for(uint32_t n=selected;n>0;--n) {
        const uint32_t index=(g_writeHead+RING_LINES-n)%RING_LINES;
        for(uint32_t j=0;j<RING_COLS && g_ring[index][j];++j)out[pos++]=g_ring[index][j];
        out[pos++]='\n';
    }
    SpinLockRelease(&g_ringLock);
    return static_cast<int>(pos);
}
#ifdef BROOK_DEBUG_RING_TEST
int DebugOverlayTestPanicSnapshotBusy(char* out,uint32_t capacity)
{
    SpinLockAcquire(&g_ringLock);
    const int result=DebugOverlayTryPanicSnapshot(out,capacity);
    SpinLockRelease(&g_ringLock);
    return result;
}
int DebugOverlayTestReadRangeBusy(uint32_t* cursor,char* out,uint32_t lineLen)
{
    uint32_t total=0,skipped=0;
    SpinLockAcquire(&g_ringLock);
    const int result=DebugOverlayTryReadRange(cursor,out,1,lineLen,&total,&skipped);
    SpinLockRelease(&g_ringLock);
    return result;
}
#endif

#ifndef BROOK_DEBUG_RING_TEST
// --- Kernel console window thread ------------------------------------------

static constexpr uint32_t CONSOLE_W      = 800;
static constexpr uint32_t CONSOLE_H      = 1000;
static constexpr uint32_t CONSOLE_BG     = 0x001A1A2E;  // dark blue-grey
static constexpr uint32_t CONSOLE_FG_R   = 0xC0;
static constexpr uint32_t CONSOLE_FG_G   = 0xE0;
static constexpr uint32_t CONSOLE_FG_B   = 0xC0;

// Render a single glyph into the VFB at pixel position (px, py).
static void RenderGlyph(const FontAtlas& fa, uint32_t* vfb, uint32_t stride, uint32_t w, uint32_t h,
                         int px, int py, int codepoint)
{
    if (codepoint < static_cast<int>(fa.firstChar) ||
        codepoint >= static_cast<int>(fa.firstChar + fa.glyphCount))
        return;

    const GlyphInfo& gi = fa.glyphs[codepoint - static_cast<int>(fa.firstChar)];
    int gw = gi.atlasX1 - gi.atlasX0;
    int gh = gi.atlasY1 - gi.atlasY0;
    int drawX = px + gi.bearingX;
    int drawY = py + fa.ascent - gi.bearingY;

    for (int row = 0; row < gh; row++)
    {
        int sy = drawY + row;
        if (sy < 0 || static_cast<uint32_t>(sy) >= h) continue;
        for (int col = 0; col < gw; col++)
        {
            int sx = drawX + col;
            if (sx < 0 || static_cast<uint32_t>(sx) >= w) continue;

            uint8_t cov = fa.pixels[(gi.atlasY0 + row) * static_cast<int>(fa.atlasWidth)
                                     + (gi.atlasX0 + col)];
            if (!cov) continue;

            uint32_t& dst = vfb[sy * stride + sx];
            uint32_t dR = (dst >> 16) & 0xFF;
            uint32_t dG = (dst >> 8) & 0xFF;
            uint32_t dB = dst & 0xFF;
            uint32_t a = cov;
            uint32_t oR = (CONSOLE_FG_R * a + dR * (255 - a)) / 255;
            uint32_t oG = (CONSOLE_FG_G * a + dG * (255 - a)) / 255;
            uint32_t oB = (CONSOLE_FG_B * a + dB * (255 - a)) / 255;
            dst = (oR << 16) | (oG << 8) | oB;
        }
    }
}


static void KernelConsoleThread(void* /*arg*/)
{
    Process* self = ProcessCurrent();

    // Reserve one screen-sized backing for this diagnostic pane. Resizing only
    // changes its viewport: no allocation per mouse motion, and no stale fixed
    // 800x400 content under a larger frame. Kernel-owned pixels have no client
    // that can acknowledge WM resize events.
    uint32_t backingW=CONSOLE_W,backingH=CONSOLE_H;
    TtyGetFramebufferDimensions(&backingW,&backingH,nullptr);
    if (!CompositorSetupProcess(self, 20, 60, backingW, backingH, 1))
    {
        SerialPuts("KCONSOLE: failed to set up VFB\n");
        return;
    }

    // Create a focusable read-only log window without stealing initial focus. Send it to the
    // back so it never occludes focused application windows: the kconsole thread
    // may create this window after apps have already launched, and a passive log
    // pane stealing the top z-order would otherwise hide them.
    uint32_t initialW=WmMetric(CONSOLE_W), initialH=WmMetric(CONSOLE_H);
    if(initialW>backingW)initialW=backingW;
    if(initialH>backingH)initialH=backingH;
    const auto initial=ConsoleFitInitial(backingW,WmDesktopHeight(backingH),initialW,initialH,
                                         static_cast<uint32_t>(WmDesktopMetrics().border()),static_cast<uint32_t>(WmDesktopMetrics().title()));
    if(!initial.width || !initial.height) { SerialPuts("KCONSOLE: display too small\n"); return; }
    int consoleIdx = WmCreateWindow(self, static_cast<int16_t>(initial.x), static_cast<int16_t>(initial.y),
                   static_cast<uint16_t>(initial.width),
                   static_cast<uint16_t>(initial.height), "Kernel Console", 1, true, false,
                   /*cooperativeClose=*/true);
    if (consoleIdx >= 0)
        WmSendToBack(consoleIdx);

    uint32_t width=0,height=0;

    // Local display buffer — stores what's currently rendered
    // We keep a full screen of lines and render on change.
    static char dispBuf[64][RING_COLS + 1];
    uint32_t dispCount = 0;
    uint32_t lastTotal = 0;
    uint32_t lastScale = 0;
    uint32_t lastVisibleHeight = 0;
    uint64_t incarnation = 0;
    ConsoleViewport view;
    bool scrollPending = false;

    for (;;)
    {
        uint32_t nowTotal = DebugOverlayTotalLines();
        BrookWindowState geometry{};
        if(consoleIdx<0 || WmSnapshotOwnedWindowState(self,static_cast<uint32_t>(consoleIdx+1),incarnation,&geometry))return;
        if(!incarnation)incarnation=geometry.incarnation;
        uint32_t nextW=geometry.width<backingW?geometry.width:backingW;
        uint32_t nextH=geometry.height<backingH?geometry.height:backingH;
        uint32_t scale=WmGetAppliedScale();
        const FontAtlas& fa=WmDesktopFont();
        uint32_t lineH=fa.lineHeight>0?static_cast<uint32_t>(fa.lineHeight):16;
        // The WM preserves client geometry when the desktop scale changes;
        // the larger taskbar may cover its lower rows. Keep the full client
        // buffer geometry but place the newest lines in the visible part.
        uint32_t visibleHeight=ConsoleVisibleHeight(geometry.client_y,nextH,WmDesktopHeight(backingH));
        uint32_t visibleLines=visibleHeight>4?(visibleHeight-4)/lineH:0;
        if(visibleLines>64)visibleLines=64;
        bool scrolled=false;
        Window::WmInputEvent events[16];
        int n=WmInputPopOwned(self,static_cast<uint32_t>(consoleIdx+1),incarnation,events,16);
        if(n<0)return;
        for(int i=0;i<n;++i) {
            // Returning reaps this window and its VFB with the console thread.
            // The log producer and ring are independent of the window.
            if(events[i].type==WM_EVT_CLOSE_REQUESTED)return;
            int lines=0;
            if(events[i].type==static_cast<uint8_t>(InputEventType::MouseScroll))
                lines=static_cast<int8_t>(events[i].scanCode)*3;
            else if(events[i].type==static_cast<uint8_t>(InputEventType::KeyPress)) {
                int page=visibleLines>1?static_cast<int>(visibleLines)-1:1;
                if(events[i].scanCode==SC_EXT_PGUP)lines=page;
                else if(events[i].scanCode==SC_EXT_PGDN)lines=-page;
                else if(events[i].scanCode==SC_EXT_UP)lines=1;
                else if(events[i].scanCode==SC_EXT_DOWN)lines=-1;
                else if(events[i].scanCode==SC_EXT_HOME)lines=RING_LINES;
                else if(events[i].scanCode==SC_EXT_END)lines=-static_cast<int>(RING_LINES);
            }
            if(!lines)continue;
            view.Scroll(lines,nowTotal,RING_LINES-1,visibleLines);
            scrolled=true;
        }
        // A minimized or hidden console renders nothing; the change stays
        // pending (lastTotal is not advanced) until it is shown again.
        const bool shown=(geometry.flags&BROOK_WINDOW_STATE_VISIBLE) &&
                         !(geometry.flags&BROOK_WINDOW_STATE_MINIMIZED);
        if(scrolled)scrollPending=true;
        if (shown && (nowTotal != lastTotal || width!=nextW || height!=nextH || scale!=lastScale ||
            visibleHeight!=lastVisibleHeight || scrollPending))
        {
            scrollPending=false;
            width=nextW;height=nextH;
            // New content available — re-render the VFB.
            // Read all available lines from ring (up to visible count).
            // We want the LATEST visibleLines lines, not just new ones.
            SpinLockAcquire(&g_ringLock);

            uint32_t totalAvail = g_totalLines;
            uint32_t startLine,count;
            view.Range(totalAvail,RING_LINES-1,visibleLines,startLine,count);

            for (uint32_t i = 0; i < count; i++)
            {
                uint32_t ringIdx = (startLine + i) % RING_LINES;
                const char* src = g_ring[ringIdx];
                uint32_t j = 0;
                while (j < RING_COLS && src[j]) { dispBuf[i][j] = src[j]; j++; }
                dispBuf[i][j] = '\0';
            }
            dispCount = count;
            // Update read cursor so we don't re-read
            g_readHead = totalAvail;

            SpinLockRelease(&g_ringLock);
            lastTotal = nowTotal;
            lastScale = scale;
            lastVisibleHeight = visibleHeight;

            // Clear VFB to background
            uint32_t* vfb = self->fbVirtual;
            for(uint32_t y=0;y<height;++y)
                for(uint32_t x=0;x<width;++x)vfb[y*width+x]=CONSOLE_BG;

            // Render text lines
            for (uint32_t i = 0; i < dispCount; i++)
            {
                int px = 4; // left margin
                int py = 2 + static_cast<int>(i * lineH);
                const char* line = dispBuf[i];
                for (const char* cp = line; *cp; ++cp)
                {
                    unsigned code=static_cast<unsigned char>(*cp);
                    if(code<fa.firstChar || code>=fa.firstChar+fa.glyphCount)continue;
                    int advance=fa.glyphs[code-fa.firstChar].advance;
                    if(advance<=0)continue;
                    if(px+advance>static_cast<int>(width))break;
                    RenderGlyph(fa, vfb, width, width, height, px, py, code);
                    px += advance;
                }
            }

            // Publish tightly packed viewport geometry for both software and
            // GPU texture paths; allocation capacity remains screen-sized.
            KMutexLock(&self->framebufferLock);
            self->fbVfbWidth=width;self->fbVfbHeight=height;self->fbVfbStride=width;
            KMutexUnlock(&self->framebufferLock);
            ProcessFramebufferMarkDirty(self);
            CompositorWake();
        }

        // Sleep briefly, then check for new content
        self->wakeupTick = ApicTickCount() + 100; // ~100ms
        SchedulerBlock(self);
    }
}

void KernelConsoleSpawn()
{
    Process* thread = KernelThreadCreate("kconsole", KernelConsoleThread, nullptr);
    if (!thread)
    {
        SerialPuts("KCONSOLE: failed to create thread\n");
        return;
    }
    SchedulerAddProcess(thread);
    SerialPrintf("KCONSOLE: spawned pid=%u\n", thread->pid);
}

// --- TCP debug server thread -----------------------------------------------

static constexpr uint16_t DEBUG_TCP_PORT = 1234;
#if defined(BROOK_BRIDGE_V3)
// An unproved peer may hold the single listener only for this interval.
static constexpr uint64_t TCP_REMOTE_HELLO_TIMEOUT_MS = 2000;
#else
static constexpr uint32_t TCP_LINE_LEN   = 160;
static constexpr uint32_t TCP_BATCH      = 32; // lines per send batch
// A partial framed command must not monopolize the single debug listener.
// Legacy passive log viewers and idle framed clients are unaffected.
static constexpr uint64_t TCP_PARTIAL_FRAME_TIMEOUT_MS = 10000;
#endif
static constexpr uint64_t TCP_LOCAL_REQUEST_TIMEOUT_MS = 250;
// Recovery starts this before desktop handoff; the desktop script may request
// it again. Keep one listener, including during concurrent spawn attempts.
static uint32_t g_debugTcpSpawned = 0;
#if defined(BROOK_BRIDGE_V3) && !defined(BROOK_GENERIC_INSTALL)
static uint32_t g_debugRoSpawned = 0;
#endif

#if !defined(BROOK_BRIDGE_V3)
static bool DebugTcpSendAll(int socket, const char* bytes, uint32_t length, uint64_t deadline=0)
{
    uint32_t sent = 0;
    while (sent < length) {
        const int result = deadline ? SockSendUntil(socket, bytes + sent, length - sent, deadline)
                                    : SockSend(socket, bytes + sent, length - sent);
        if (result <= 0 || static_cast<uint32_t>(result) > length - sent) return false;
        sent += static_cast<uint32_t>(result);
    }
    return true;
}
#endif

static bool DebugTcpLocalPeer(uint32_t address, bool localIngress)
{
    if (localIngress || !address || Ipv4IsLoopback(address)) return true;
    InterfaceView interfaces[NET_MAX_IFS + 1];
    const auto count = NetInterfaceViews(interfaces, NET_MAX_IFS + 1);
    for (uint32_t i = 0; i < count; ++i)
        if (interfaces[i].address == address) return true;
    return false;
}

#if !defined(BROOK_BRIDGE_V3)
static void DebugTcpRejectLocal(const char* command, uint32_t tokenBytes)
{
    BridgeReplyBuffer<DebugChannelSend> reply;
    auto marker = [&](const char* prefix) {
        reply.text(prefix);
        for (uint32_t i = 0; i < tokenBytes; ++i) reply.append(command[i + 1]);
        reply.append('\n');
    };
    if (tokenBytes) marker("BRIDGE_BEGIN ");
    reply.text("{\"bridge_error\":\"local connections are read-only\"}\n");
    if (tokenBytes) marker("BRIDGE_END ");
    reply.send();
}
#endif

static void DebugTcpThread(void* role)
{
    auto* running=static_cast<uint32_t*>(role);
    const bool readOnly=running!=&g_debugTcpSpawned;
    const uint16_t port=readOnly?DebugBridgeRoPort:DEBUG_TCP_PORT;
    // Create listen socket
    int listenSock = SockCreate(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock < 0)
    {
        SerialPuts("DEBUG_TCP: failed to create socket\n");
        __atomic_store_n(running,0,__ATOMIC_RELEASE);
        return;
    }

    SockAddrIn addr;
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    addr.sin_addr   = 0; // INADDR_ANY

    if (SockBind(listenSock, &addr) < 0)
    {
        SerialPuts("DEBUG_TCP: bind failed\n");
        SockClose(listenSock);
        __atomic_store_n(running,0,__ATOMIC_RELEASE);
        return;
    }

#if defined(BROOK_BRIDGE_V3)
    // Two ready requests from one host can queue while another peer has room.
    constexpr int PendingConnections = 3;
#else
    constexpr int PendingConnections = 2;
#endif
    if (SockListen(listenSock, readOnly?1:PendingConnections) < 0)
    {
        SerialPuts("DEBUG_TCP: listen failed\n");
        SockClose(listenSock);
        __atomic_store_n(running,0,__ATOMIC_RELEASE);
        return;
    }

    KPrintf("DEBUG_TCP: listening on port %u%s\n",port,readOnly?" (read-only)":"");

    // Accept loop — handle one client at a time
    uint64_t nextUploadSweep=0;
    for (;;)
    {
#if defined(BROOK_GENERIC_INSTALL) && defined(BROOK_BRIDGE_V3)
        if (!DebugBridgeV3Available()) {
            SockClose(listenSock);
            __atomic_store_n(&g_debugTcpSpawned, 0, __ATOMIC_RELEASE);
            // If a replacement completed while this worker was still marked
            // spawned, give the replacement one chance to own the port.
            DebugTcpSpawn();
            return;
        }
#endif
        const uint64_t now=ApicTickCount();
        if(!readOnly && now>=nextUploadSweep) {
            DebugJobsSweepUploads();
            nextUploadSweep=now+1000;
        }
        SockAddrIn peer{};
        bool localIngress = false;
        int clientSock = SockAccept(listenSock, &peer, &localIngress);
        if (clientSock < 0)
        {
            // Brief pause then retry
            Process* self = ProcessCurrent();
            self->wakeupTick = ApicTickCount() + 500;
            SchedulerBlock(self);
            continue;
        }

        const bool local = DebugTcpLocalPeer(peer.sin_addr, localIngress);
#if defined(BROOK_BRIDGE_V3)
        const auto deadline = ApicTickCount() +
            (local ? TCP_LOCAL_REQUEST_TIMEOUT_MS : TCP_REMOTE_HELLO_TIMEOUT_MS);
        NetCountDebugClient(true);
        DebugBridgeV3Serve(clientSock, peer.sin_addr, local, deadline, readOnly);
        NetCountDebugClient(false);
        if (local) SockUnrefUntil(clientSock, deadline);
        else SockUnrefBefore(clientSock, ApicTickCount() + TCP_LOCAL_REQUEST_TIMEOUT_MS);
#else
        const uint64_t localDeadline = local ? ApicTickCount() + TCP_LOCAL_REQUEST_TIMEOUT_MS : 0;
        NetCountDebugClient(true);
        // Per-connection traces are `log level tcp debug`; `tcp stats`
        // keeps the totals. A polling bridge connects several times a second.
        if (KLogEnabled(LogCat::Tcp, LogLevel::Debug))
            SerialPrintf("DEBUG_TCP: client connected (sock %d)\n", clientSock);

        // Send banner
        const char* banner = "=== Brook OS Debug Console ===\r\n";
        if (!DebugTcpSendAll(clientSock, banner, strlen(banner), localDeadline)) {
            NetCountDebugClient(false);
            if (local) SockUnrefUntil(clientSock, localDeadline);
            else SockUnref(clientSock);
            continue;
        }

        // Stream ring buffer content AND handle incoming commands
        uint32_t cursor = 0; // start from beginning of ring
        char lineBuf[TCP_BATCH][TCP_LINE_LEN + 1];
        char cmdBuf[256];
        int  cmdLen = 0;
        bool framedClient=false,classifiedClient=false;
        const uint64_t classifyDeadline=ApicTickCount()+50;
        uint64_t partialDeadline=0;

        for (;;)
        {
            if (local && ApicTickCount() >= localDeadline) goto client_done;
            // --- Check for incoming commands (non-blocking) ---
            if (SockPollReady(clientSock, true, false)) {
                char tmp[128];
                // Never block this service loop: readiness was just seen, and a
                // raced drain (-EAGAIN) only means there is nothing yet.
                int n = SockRecv(clientSock, tmp, sizeof(tmp) - 1, true);
                if (n == -11) n = 0;
                else if (n <= 0) goto client_done; // disconnect or error
                // Accumulate into cmdBuf, dispatch on newline
                for (int i = 0; i < n; i++) {
                    if (framedClient && cmdLen > 0 && partialDeadline && ApicTickCount() >= partialDeadline) {
                        SerialPuts("DEBUG_TCP: incomplete framed command timed out\n");
                        goto client_done;
                    }
                    char c = tmp[i];
                    if (cmdLen == 0 && c == '@') framedClient = true;
                    if(!classifiedClient && c!='\n' && c!='\r') {
                        classifiedClient=true;framedClient=c=='@';
                    }
                    if (c == '\n' || c == '\r') {
                        if (cmdLen > 0) {
                            cmdBuf[cmdLen] = '\0';
                            const bool framed=cmdBuf[0]=='@';
                            if(framed)framedClient=true;
                            // Framed requests come only from bridge clients;
                            // they refresh (never create) agent presence.
                            if(framed && !local)DebugPresenceRequestBegin(peer.sin_addr);
                            DebugChannelSetReplySock(clientSock, localDeadline);
                            if (local) {
                                const auto request = DebugLocalRequestPolicy(cmdBuf, static_cast<uint32_t>(cmdLen));
                                if (request.allowed)
                                    DebugHandleCommand(cmdBuf, static_cast<uint32_t>(cmdLen));
                                else
                                    DebugTcpRejectLocal(cmdBuf, request.tokenBytes);
                            } else {
                                DebugHandleCommand(cmdBuf, static_cast<uint32_t>(cmdLen));
                            }
                            DebugChannelClearReplySock();
                            if (local) goto client_done;
                            if(framed)DebugPresenceRequestEnd();
                            cmdLen = 0;
                            partialDeadline = 0;
                        }
                    } else if (cmdLen < static_cast<int>(sizeof(cmdBuf)) - 1) {
                        if (framedClient && cmdLen == 0)
                            partialDeadline = ApicTickCount() + TCP_PARTIAL_FRAME_TIMEOUT_MS;
                        cmdBuf[cmdLen++] = c;
                    }
                }
            }

            if (framedClient && cmdLen > 0 && partialDeadline && ApicTickCount() >= partialDeadline) {
                SerialPuts("DEBUG_TCP: incomplete framed command timed out\n");
                goto client_done;
            }

            // Framed bridge RPCs carry their own replies and read serial logs
            // separately. Replaying the entire log ring after each short RPC
            // delays FIN handling/accept and can fill the pending TCP queue.
            if(local || framedClient || (!classifiedClient && ApicTickCount()<classifyDeadline)) {
                SchedulerSleepMs(2);
                continue;
            }

            // --- Stream log lines ---
            uint32_t count = DebugOverlayReadFrom(&cursor,
                reinterpret_cast<char*>(lineBuf), TCP_BATCH, TCP_LINE_LEN + 1);

            for (uint32_t i = 0; i < count; i++)
            {
                uint32_t len = 0;
                while (len < TCP_LINE_LEN && lineBuf[i][len]) len++;
                // Keep the ring copy width at 160, and frame into separate
                // storage with room for both CR and LF (no trailing NUL needed).
                char framed[TCP_LINE_LEN + 2];
                memcpy(framed, lineBuf[i], len);
                framed[len] = '\r';
                framed[len + 1] = '\n';
                if (!DebugTcpSendAll(clientSock, framed, len + 2))
                    goto client_done;
            }

            if (count == 0)
            {
                // No new data — sleep briefly
                Process* self = ProcessCurrent();
                self->wakeupTick = ApicTickCount() + 200; // ~200ms
                SchedulerBlock(self);
            }
        }

    client_done:
        NetCountDebugClient(false);
        if (KLogEnabled(LogCat::Tcp, LogLevel::Debug))
            SerialPuts("DEBUG_TCP: client disconnected\n");
        if (local) SockUnrefUntil(clientSock, localDeadline);
        else SockUnref(clientSock);
#endif
    }
}

#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
bool DebugTcpStoppedForPairing()
{
    return __atomic_load_n(&g_debugTcpSpawned, __ATOMIC_ACQUIRE) == 0;
}
#endif

static void DebugTcpSpawnOnce(uint32_t* running,const char* name)
{
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(running,&expected,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return;
    Process* thread=KernelThreadCreate(name,DebugTcpThread,running);
    if(!thread) {
        SerialPuts("DEBUG_TCP: failed to create thread\n");
        __atomic_store_n(running,0,__ATOMIC_RELEASE);
        return;
    }
    SchedulerAddProcess(thread);
    SerialPrintf("DEBUG_TCP: spawned pid=%u\n",thread->pid);
}

#if defined(BROOK_GENERIC_INSTALL)
// Generic startup is reachable only through the v3 admission wrapper
// (DebugTcpSpawn in debug_bridge_v3_generic.cpp). The generic Dell line has
// no read-only listener.
void DebugTcpStart()
{
    DebugTcpSpawnOnce(&g_debugTcpSpawned,"debug_tcp");
}
#else
void DebugTcpSpawn()
{
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    return;
#endif
    DebugTcpSpawnOnce(&g_debugTcpSpawned,"debug_tcp");
#if defined(BROOK_BRIDGE_V3)
    DebugTcpSpawnOnce(&g_debugRoSpawned,"debug_tcp_ro");
#endif
}
#endif

#endif // BROOK_DEBUG_RING_TEST
} // namespace brook
