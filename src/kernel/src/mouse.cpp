// mouse.cpp — compiled with -mgeneral-regs-only (ISR file).
//
// PS/2 mouse driver using the auxiliary port on the 8042 controller.
// Receives 3-byte packets: [status, deltaX, deltaY].
// Updates cursor position and pushes events to the input subsystem.

#include "mouse.h"
#include "cursor_timing.h"
#include "tsc_clock.h"
#include "kernel_constinit.h"
#include "spinlock.h"
#include "desktop_pointer_motion.h"
#include "fw_cfg.h"
#include "vmware_platform.h"
#include "vmmouse.h"
#include "input.h"
#include "compositor.h"
#include "idt.h"
#include "apic.h"
#include "serial.h"
#include "kprintf.h"
#include "portio.h"
#include "irq_wrapper.h"
#include "keyboard.h"
#include "synaptics_touchpad.h"
#include "synaptics_tap.h"
#include "ps2_aux_reset.h"
#include "dell_input_diagnostics.h"

namespace brook {
uint32_t WmGetAppliedScale();
bool WmPointerCaptureActive();

// ---------------------------------------------------------------------------
// Port I/O
// ---------------------------------------------------------------------------

// Wait for the 8042 input buffer to be empty (ready to accept a command).
static void WaitWrite()
{
    const uint64_t start = ApicTickCount();
    for (int i = 0; i < 100000; i++) {
        if ((inb(0x64) & 0x02) == 0) return;
        if ((i & 63) == 63 && ApicTickCount() - start >= 50) return;
    }
}

// Wait for the 8042 output buffer to have data. Bounded by both an
// iteration count (the historic bound, valid even without a running clock)
// and elapsed time: where firmware emulates the 8042 in SMM (USB legacy
// support on desktop boards), one status read can take several microseconds,
// so 100000 reads were ~0.5 s per wait with no mouse attached.
static bool WaitReadMs(uint64_t ms)
{
    const uint64_t start = ApicTickCount();
    for (int i = 0; i < 100000; i++) {
        if (inb(0x64) & 0x01) return true;
        if ((i & 63) == 63 && ApicTickCount() - start >= ms) return false;
    }
    return false;
}
// Send a command byte to the PS/2 auxiliary (mouse) port.
static Ps2AuxReply MouseCmd(uint8_t cmd)
{
    return Ps2AuxObservedCommand(cmd,WaitWrite,[](uint16_t port,uint8_t byte){outb(port,byte);},
                                 []{return WaitReadMs(100);},[]{return inb(0x60);});
}

// Send a command to the 8042 controller itself.
static void CtrlCmd(uint8_t cmd)
{
    WaitWrite();
    outb(0x64, cmd);
}


// Checked variants used for Synaptics negotiation: a missing ACK or reply is
// reported instead of silently consuming whatever byte comes next.
static bool AuxRead(uint8_t& out)
{
    for (int i = 0; i < 200000; i++)
        if (inb(0x64) & 0x01) { out = inb(0x60); return true; }
    return false;
}
static bool AuxCommand(uint8_t cmd)
{
    WaitWrite();
    outb(0x64, 0xD4);
    WaitWrite();
    outb(0x60, cmd);
    uint8_t ack = 0;
    return AuxRead(ack) && ack == 0xFA;
}
// Synaptics "special" command: E6 then four E8 carrying the argument 2 bits at a time.
static bool SynSpecial(uint8_t arg)
{
    return SynapticsSendSpecial(arg,AuxCommand);
}
static bool SynQuery(uint8_t query, uint8_t (&r)[3])
{
    return SynapticsReadQuery(query,r,AuxCommand,AuxRead);
}
static bool SynSetMode(uint8_t mode)
{
    return SynSpecial(mode) && AuxCommand(0xF3) && AuxCommand(0x14);
}

// ---------------------------------------------------------------------------
// Mouse state
// ---------------------------------------------------------------------------

static IrqSpinLock g_pointerPositionLock;
static CursorMotionBatch g_cursorMotion;
static int32_t g_fractionX=0,g_fractionY=0;
static uint32_t g_motionScale=100;
static volatile int32_t  g_mouseX   = 0;
static volatile int32_t  g_mouseY   = 0;
static volatile uint32_t g_maxX     = 1920;
static volatile uint32_t g_maxY     = 1080;
// The pointer stays on an output: g_maxX/g_maxY bound the desktop union and
// the rectangles below hold its outputs (none: the union is the one rect).
// Zero-initialised (.bss). Guarded by g_pointerPositionLock.
static brook::OutputRect g_pointerOutputs[brook::OutputMax];
static uint32_t g_pointerOutputCount;
static bool g_pointerPlaced;
static void ClampPointerToOutputsLocked()
{
    if (!brook::OutputMultiSupported) return; // one rect: the extent clamp is the clamp
    int32_t x = g_mouseX, y = g_mouseY;
    const uint32_t moved = brook::DesktopClampToOutputs(g_pointerOutputs, g_pointerOutputCount, x, y);
    if (moved & 1u) g_fractionX = 0;
    if (moved & 2u) g_fractionY = 0;
    g_mouseX = x; g_mouseY = y;
}
static volatile uint8_t  g_buttons  = 0;
static volatile uint8_t  g_prevButtons = 0;
static bool              g_mouseInit = false;
static bool              g_usbMouseAvailable = false;
static uint8_t           g_usbMouseButtons = 0;
static uint8_t           g_mouseId   = 0;   // 0=3-byte legacy, 3=IntelliMouse wheel, 4=Explorer (5 btn + H wheel)
static uint8_t           g_packetLen = 3;
static bool              g_vmmouseActive = false;
static bool              g_vmmouseRelative = false;
static bool              g_vmmouseYUp = false;

// Synaptics absolute mode (6-byte packets). g_synWanted is the runtime switch
// (boot default on); g_synActive is set only after detection and mode set
// succeeded, otherwise the relative IntelliMouse path below stays in use.
static bool                 g_synWanted = true;
static volatile bool        g_synActive = false;
static SynapticsIdentity    g_synId;
static SynapticsCaps        g_synCaps;
static uint8_t              g_synMode = 0;
static uint8_t              g_synModeReadback = 0;
static bool                 g_synAgm = false;
// Raw 3-byte replies: identify, capabilities, ext 0x09, ext 0x0c, modes, max
// coords 0x0d, min coords 0x0f; bit i of g_synRawValid set when reply i was read.
static uint8_t              g_synRaw[MouseTouchpadRawReplies][3];
static SynapticsRange       g_synRange;
static uint8_t              g_synRawValid = 0;
static const char*          g_synReason = "not attempted";
BROOK_CONSTINIT static SynapticsGesture g_synGesture;
static volatile uint32_t    g_synPackets = 0, g_synResyncs = 0, g_synScrollTicks = 0;
// Tap-to-click (user setting, default off). g_synLock serialises the gesture
// and tap state between IRQ12, the LAPIC timer poll that releases a tap whose
// drag window expired without further packets, and the runtime setters.
static IrqSpinLock          g_synLock;
BROOK_CONSTINIT static SynapticsTap g_synTap;
static uint8_t              g_synPhysButtons = 0;   // physical buttons as last reported
volatile uint64_t           g_touchpadTapDeadline = 0;
// Raw packet trace (debug bridge "input touchpad trace"): a ring of the most
// recent packets, written under g_synLock only while g_synTraceOn.
static volatile bool        g_synTraceOn = false;
static MouseTouchpadTraceEntry g_synTrace[MouseTouchpadTraceCapacity];
static uint32_t             g_synTraceTotal = 0;
static uint64_t             g_synTraceStartMs = 0;

// 4-byte packet assembly for IntelliMouse modes.
static uint8_t  g_packetBuf[6];
static uint8_t  g_packetIdx = 0;

// Input device for the input subsystem
static InputDeviceOps g_mouseOps = { "ps2_mouse", nullptr };
static InputDevice    g_mouseInputDev = { &g_mouseOps, {}, 0, 0, nullptr };

static Ps2AuxSnapshot g_auxDiagnostics;
static bool g_auxDiagnosticsEnabled;
static IrqSpinLock g_auxInitLock;
static uint64_t g_auxInitRevision;

inline static void AuxCount(uint64_t& count)
{
#if defined(BROOK_GENERIC_INSTALL)
    if(__atomic_load_n(&g_auxDiagnosticsEnabled,__ATOMIC_RELAXED))
        __atomic_add_fetch(&count,1,__ATOMIC_RELAXED);
#else
    (void)count;
#endif
}

void MouseAuxSeatDelivered(const InputDevice* device)
{
    if(device==&g_mouseInputDev)AuxCount(g_auxDiagnostics.counts.seatDelivered);
}

static Ps2AuxCounters AuxCountersSnapshot()
{
    const auto& c=g_auxDiagnostics.counts;
    const auto load=[](const uint64_t& value){return __atomic_load_n(&value,__ATOMIC_RELAXED);};
    return {load(c.irq),load(c.empty),load(c.bytes),load(c.otherStatus),load(c.packets),
            load(c.syncRejects),load(c.overflow),load(c.queued),load(c.queueFull),load(c.seatDelivered)};
}

Ps2AuxSnapshot MouseAuxSnapshot()
{
    const auto flags=IrqSpinLockAcquire(&g_auxInitLock);
    Ps2AuxSnapshot result{g_auxDiagnostics.module,g_auxDiagnostics.direct,AuxCountersSnapshot()};
    IrqSpinLockRelease(&g_auxInitLock,flags);
    return result;
}

uint64_t MouseAuxRevision()
{
    const auto c=AuxCountersSnapshot();
    return __atomic_load_n(&g_auxInitRevision,__ATOMIC_RELAXED) + c.irq + c.queued + c.queueFull + c.seatDelivered;
}

static void AuxQueuePointer(const InputEvent& event)
{
    if(InputDevicePush(&g_mouseInputDev,event))AuxCount(g_auxDiagnostics.counts.queued);
    else AuxCount(g_auxDiagnostics.counts.queueFull);
}

// Push motion, scroll and button events for one decoded packet.
static void EmitPointer(int32_t dx, int32_t dyDown, int8_t wheelY, int8_t wheelX, uint8_t buttons,
                        int32_t fineY120 = 0, int32_t fineX120 = 0, uint8_t scrollFlags = 0,
                        bool absoluteMoved = false)
{
    // A wheel tick is 120; a touchpad reports its finer motion as well.
    if (!fineY120) fineY120 = int32_t(wheelY) * 120;
    if (!fineX120) fineX120 = int32_t(wheelX) * 120;
    // Only the desktop position is scaled; the event below retains raw deltas.
    if (dx || dyDown) MouseMoveRelative(dx, dyDown);
    g_prevButtons = g_buttons;
    g_buttons = buttons;
    if (dx || dyDown || absoluteMoved)
    {
        InputEvent ev{};
        ev.type     = absoluteMoved ? InputEventType::MouseMove : InputEventType::MouseRelativeMove;
        ev.scanCode = g_buttons;
        ev.deltaX = dx;
        ev.deltaY = dyDown;
        AuxQueuePointer(ev);
    }
    if (wheelY || wheelX || fineY120 || fineX120 || (scrollFlags & BROOK_WM_SCROLL_END))
    {
        InputEvent ev{};
        ev.type     = InputEventType::MouseScroll;
        ev.scanCode = static_cast<uint8_t>(wheelY); // int8 dy (up positive)
        ev.ascii    = static_cast<char>(wheelX);    // int8 dx (right positive)
        ev.modifiers = g_buttons;
        ev.scrollFlags = scrollFlags;
        ev.deltaY = fineY120;
        ev.deltaX = fineX120;
        AuxQueuePointer(ev);
    }
    uint8_t changed = g_buttons ^ g_prevButtons;
    for (uint8_t bit = 0; bit < MOUSE_BTN_COUNT; bit++)
    {
        if (changed & (1 << bit))
        {
            InputEvent ev{};
            ev.type     = (g_buttons & (1 << bit)) ? InputEventType::MouseButtonDown
                                                   : InputEventType::MouseButtonUp;
            ev.scanCode = bit;
            ev.modifiers = g_buttons;
            AuxQueuePointer(ev);
        }
    }
    CompositorWake();
    InputWakeWaiters();
}

static int8_t ClampTicks(int32_t v) { return static_cast<int8_t>(v > 127 ? 127 : v < -127 ? -127 : v); }

static vmmouse::Reply VmMouseCall(uint32_t command, uint32_t argument)
{
    uint32_t a = vmmouse::Magic, b = argument, c = command, d = 0x5658;
    VmwareBackdoor(a, b, c, d);
    return {a, b, c, d};
}

static bool SetNormalizedPosition(uint32_t x, uint32_t y)
{
    const auto flags = IrqSpinLockAcquire(&g_pointerPositionLock);
    int32_t newX = vmmouse::Pixel(x, g_maxX);
    int32_t newY = vmmouse::Pixel(y, g_maxY);
    if (brook::OutputMultiSupported)
        brook::DesktopClampToOutputs(g_pointerOutputs, g_pointerOutputCount, newX, newY);
    const bool changed = newX != g_mouseX || newY != g_mouseY;
    if (changed) g_cursorMotion = {};
    g_mouseX = newX;
    g_mouseY = newY;
    g_fractionX = g_fractionY = 0;
    IrqSpinLockRelease(&g_pointerPositionLock, flags);
    return changed;
}

static void DispatchVmMouse()
{
    const bool captured = WmPointerCaptureActive();
    if (captured != g_vmmouseRelative) {
        VmMouseCall(vmmouse::Command, captured ? vmmouse::Relative : vmmouse::Absolute);
        g_vmmouseRelative = captured;
    }
    if (vmmouse::Drain(VmMouseCall, [captured](const vmmouse::Packet& packet) {
        if (packet.relative) {
            // VMware follows PS/2's upward-positive Y. QEMU's VMMouse
            // copies its input's downward-positive Y into the relative packet.
            EmitPointer(vmmouse::RelativeDelta(packet.x), vmmouse::RelativeDelta(packet.y, g_vmmouseYUp),
                        ClampTicks(packet.wheel), 0, packet.buttons);
        } else {
            const bool moved = !captured && SetNormalizedPosition(packet.x, packet.y);
            EmitPointer(0, 0, ClampTicks(packet.wheel), 0, packet.buttons, 0, 0, 0, moved);
        }
    })) return;

    VmMouseCall(vmmouse::Command, vmmouse::Disable);
    g_packetIdx = 0;
    EmitPointer(0, 0, 0, 0, 0);
    __atomic_store_n(&g_vmmouseActive, false, __ATOMIC_RELEASE);
}


// Tap button transitions, each reported as its own state change on top of the
// physical buttons (g_synLock held).
static void EmitTapSteps(const SynapticsTapOutput& t)
{
    for (uint8_t i = 0; i < t.steps; ++i)
        EmitPointer(0, 0, 0, 0, static_cast<uint8_t>(g_synPhysButtons | t.mask[i]));
}
static void PublishTapDeadline()
{
    __atomic_store_n(&g_touchpadTapDeadline, g_synTap.Deadline(), __ATOMIC_RELEASE);
}

// Synaptics absolute-mode byte handler (IRQ context).
static void SynapticsByte(uint8_t data)
{
    if (!SynapticsByteValid(g_packetIdx, data))
    {
        AuxCount(g_auxDiagnostics.counts.syncRejects);
        ++g_synResyncs;
        // A rejected byte may be the start of the next packet. Contact state
        // from before the loss is no longer trustworthy.
        const auto flags = IrqSpinLockAcquire(&g_synLock);
        if (g_synGesture.Reset())
            EmitPointer(0, 0, 0, 0, g_buttons, 0, 0, BROOK_WM_SCROLL_FINGER | BROOK_WM_SCROLL_END);
        EmitTapSteps(g_synTap.Reset());
        g_synGesture.SetTapDrag(false);
        PublishTapDeadline();
        IrqSpinLockRelease(&g_synLock, flags);
        g_packetIdx = 0;
        if (!SynapticsByteValid(0, data)) return;
    }
    g_packetBuf[g_packetIdx++] = data;
    if (g_packetIdx < 6) return;
    g_packetIdx = 0;
    ++g_synPackets;
    AuxCount(g_auxDiagnostics.counts.packets);
    const SynapticsPacket p = SynapticsDecodePacket(g_packetBuf, g_synCaps.clickpad());
    const auto flags = IrqSpinLockAcquire(&g_synLock);
    const SynapticsOutput o = g_synGesture.Feed(p);
    if (g_synTraceOn) {
        auto& e = g_synTrace[g_synTraceTotal % MouseTouchpadTraceCapacity];
        e.ms = static_cast<uint32_t>(ApicTickCount() - g_synTraceStartMs);
        for (int i = 0; i < 6; ++i) e.bytes[i] = g_packetBuf[i];
        e.buttons = o.buttons;
        ++g_synTraceTotal;
    }
    if (p.w != 2) {   // extended (second-finger) packets carry no contact summary
        EmitTapSteps(g_synTap.Feed(SynapticsTapInputFrom(p, g_synGesture, ApicTickCount())));
        g_synGesture.SetTapDrag(g_synTap.Dragging());
        PublishTapDeadline();
    }
    g_synPhysButtons = o.buttons;
    const uint8_t buttons = static_cast<uint8_t>(o.buttons | g_synTap.Held());
    if (o.scrollY || o.scrollX) g_synScrollTicks += uint32_t((o.scrollY < 0 ? -o.scrollY : o.scrollY) + (o.scrollX < 0 ? -o.scrollX : o.scrollX));
    if (o.dx || o.dy || o.scrollY || o.scrollX || o.scrollY120 || o.scrollX120 || o.scrollEnded || buttons != g_buttons)
        EmitPointer(o.dx, o.dy, ClampTicks(o.scrollY), ClampTicks(o.scrollX), buttons,
                    o.scrollY120, o.scrollX120,
                    BROOK_WM_SCROLL_FINGER | (o.scrollEnded ? BROOK_WM_SCROLL_END : 0));
    IrqSpinLockRelease(&g_synLock, flags);
}

// LAPIC timer (BSP) once g_touchpadTapDeadline has passed: release a tap whose
// drag window closed while the pad sent no packets.
void MouseTouchpadTapPoll(uint64_t nowMs)
{
    const auto flags = IrqSpinLockAcquire(&g_synLock);
    EmitTapSteps(g_synTap.Timeout(nowMs));
    PublishTapDeadline();
    IrqSpinLockRelease(&g_synLock, flags);
}

// ---------------------------------------------------------------------------
// IRQ12 interrupt handler
// ---------------------------------------------------------------------------

extern "C" void MouseIrqHandlerInner(void)
{
    AuxCount(g_auxDiagnostics.counts.irq);
    // On IOAPIC-based systems, IRQ12 fires specifically for mouse data.
    // Check that output buffer is full (bit 0 OBF). We intentionally do NOT
    // require the AUXB bit (bit 5) because some QEMU/KVM versions don't set
    // it reliably. Since IRQ12 only fires for mouse, OBF alone is sufficient.
    uint8_t status = inb(0x64);
    if (!(status & 0x01))
    {
        AuxCount(g_auxDiagnostics.counts.empty);
        ApicSendEoi();
        return;
    }

    uint8_t data = inb(0x60);
    AuxCount(g_auxDiagnostics.counts.bytes);
    if(!(status&0x20))AuxCount(g_auxDiagnostics.counts.otherStatus);

    // Track IRQ count — lockless UART output to avoid serial-lock deadlock
    // in ISR context (the serial lock may be held with sti during spin-wait).
    static volatile uint32_t s_irqCount = 0;
    uint32_t count = ++s_irqCount;
    if (count <= 3 || (count & 0xFF) == 0)
    {
        const char* msg = "MOUSE IRQ\r\n";
        while (*msg) {
            while ((inb(0x3FD) & 0x20) == 0) {}
            outb(0x3F8, static_cast<uint8_t>(*msg++));
        }
    }

    if (__atomic_load_n(&g_vmmouseActive, __ATOMIC_ACQUIRE))
    {
        // The auxiliary bytes are notifications while VMPort owns the pointer.
        // On failure, discard this byte and resynchronise the PS/2 parser.
        DispatchVmMouse();
        ApicSendEoi();
        return;
    }

    if (g_synActive)
    {
        SynapticsByte(data);
        ApicSendEoi();
        return;
    }

    // Synchronise to packet boundary: status byte (byte 0) always has bit 3 set.
    if (g_packetIdx == 0 && !(data & 0x08))
    {
        AuxCount(g_auxDiagnostics.counts.syncRejects);
        // Out of sync — discard and wait for a valid status byte
        ApicSendEoi();
        return;
    }

    g_packetBuf[g_packetIdx++] = data;

    if (g_packetIdx < g_packetLen)
    {
        ApicSendEoi();
        return;
    }

    // Full packet received
    g_packetIdx = 0;
    AuxCount(g_auxDiagnostics.counts.packets);

    uint8_t stat = g_packetBuf[0];
    int16_t dx   = static_cast<int16_t>(g_packetBuf[1]);
    int16_t dy   = static_cast<int16_t>(g_packetBuf[2]);

    // Sign-extend using overflow bits from status byte
    if (stat & 0x10) dx |= static_cast<int16_t>(0xFF00);
    if (stat & 0x20) dy |= static_cast<int16_t>(0xFF00);

    // Discard packets with overflow
    if (stat & 0xC0)
    {
        AuxCount(g_auxDiagnostics.counts.overflow);
        ApicSendEoi();
        return;
    }

    // Decode wheel bytes for IntelliMouse / Explorer modes.
    int8_t wheelY = 0;  // vertical scroll ticks (up positive)
    int8_t wheelX = 0;  // horizontal scroll ticks (right positive)
    uint8_t extraButtons = 0; // bits 0=btn4, 1=btn5
    if (g_packetLen == 4)
    {
        uint8_t z = g_packetBuf[3];
        if (g_mouseId == 3)
        {
            // Plain IntelliMouse: byte 3 is a signed int8 vertical Z delta.
            // IntelliMouse convention: positive = scroll DOWN.  Flip so our
            // event type uses "up positive".
            wheelY = static_cast<int8_t>(-static_cast<int8_t>(z));
        }
        else if (g_mouseId == 4)
        {
            const uint8_t axis = z & 0xc0;
            if (axis == 0x40 || axis == 0x80) {
                // Explorer 4.0 scroll-only packets have a signed six-bit
                // delta and do not carry the two extra button states.
                const int8_t ticks = (z & 0x3f) - (z & 0x20 ? 64 : 0);
                if (axis == 0x40) wheelX = -ticks;
                else wheelY = -ticks;
                extraButtons = (g_buttons >> 3) & 0x03;
            } else {
                const int8_t ticks = (z & 0x0f) - (z & 0x08 ? 16 : 0);
                wheelY = -ticks;
                extraButtons = (z >> 4) & 0x03;
            }
        }
    }

    // Only the desktop position is scaled; the event below retains raw deltas.
    MouseMoveRelative(dx, -dy);

    // Update button state (core 3 in stat, extras from wheel byte)
    g_prevButtons = g_buttons;
    g_buttons = static_cast<uint8_t>((stat & 0x07) | ((extraButtons & 0x03) << 3));

    // Push move event to input subsystem
    if (dx != 0 || dy != 0)
    {
        InputEvent ev{};
        ev.type     = InputEventType::MouseRelativeMove;
        ev.scanCode = g_buttons;
        ev.ascii    = 0;
        ev.modifiers = 0;
        ev.deltaX = dx;
        ev.deltaY = -dy;
        AuxQueuePointer(ev);
    }

    // Push scroll event
    if (wheelY != 0 || wheelX != 0)
    {
        InputEvent ev{};
        ev.type     = InputEventType::MouseScroll;
        ev.scanCode = static_cast<uint8_t>(wheelY); // int8 dy (up positive)
        ev.ascii    = static_cast<char>(wheelX);    // int8 dx (right positive)
        ev.modifiers = g_buttons;
        ev.deltaY = int32_t(wheelY) * 120;
        ev.deltaX = int32_t(wheelX) * 120;
        AuxQueuePointer(ev);
    }

    // Push button change events
    uint8_t changed = g_buttons ^ g_prevButtons;
    if (changed)
    {
        // First-N trace per button-state change so we can debug missing
        // middle-button events on real hardware.  Capped to keep serial quiet.
        static uint32_t s_btnTraces = 0;
        if (s_btnTraces++ < 32)
        {
            SerialPrintf("MOUSE: stat=0x%02x extras=0x%02x buttons=0x%02x "
                         "prev=0x%02x changed=0x%02x packetLen=%u id=%u\r\n",
                         stat, extraButtons, g_buttons, g_prevButtons,
                         changed, g_packetLen, g_mouseId);
        }
    }
    for (uint8_t bit = 0; bit < MOUSE_BTN_COUNT; bit++)
    {
        if (changed & (1 << bit))
        {
            InputEvent ev{};
            ev.type     = (g_buttons & (1 << bit))
                            ? InputEventType::MouseButtonDown
                            : InputEventType::MouseButtonUp;
            ev.scanCode = bit; // 0=left, 1=right, 2=middle
            ev.ascii    = 0;
            ev.modifiers = g_buttons;
            AuxQueuePointer(ev);
        }
    }

    // Wake the compositor so the cursor redraws immediately.
    CompositorWake();

    // Wake any processes blocked on input (e.g. for future /dev/mouse reads).
    InputWakeWaiters();

    ApicSendEoi();
}

// Naked ISR wrapper — handles SWAPGS + GPR save/restore around the inner handler.
IRQ_NAKED_HANDLER(MouseIrqHandler, MouseIrqHandlerInner)

// ---------------------------------------------------------------------------

// Relative PS/2: IntelliMouse / Explorer negotiation, 100 Hz, 4 counts/mm.
static void NegotiateRelative(Ps2AuxInitSnapshot* sample=nullptr)
{
    // IntelliMouse Explorer knock sequence.  The magic sample-rate
    // sequence enables extended PS/2 protocols:
    //   200, 100, 80  → device ID 3 (IntelliMouse: +1 byte vertical wheel)
    //   200, 200, 80  → device ID 4 (Explorer: +1 byte wheel + 2 buttons,
    //                                 some firmwares encode horizontal
    //                                 scroll in upper bits of the Z byte)
    // We only move to the next knock if the previous one succeeded.
    auto tryKnock = [](const uint8_t* rates) {
        for (int i = 0; i < 3; i++) {
            MouseCmd(0xF3);   // Set sample rate
            MouseCmd(rates[i]);
        }
    };
    auto readId = [&](bool explorer) -> uint8_t {
        const auto command=MouseCmd(0xF2);       // Get device ID.
        const bool present=WaitReadMs(100);
        const auto id=inb(0x60);
        if(sample) {
            (explorer?sample->explorerQueried:sample->wheelQueried)=true;
            (explorer?sample->explorerAck:sample->wheelAck)=command;
            (explorer?sample->explorerId:sample->wheelId)={present,id};
        }
        return id;
    };
    static const uint8_t KNOCK_WHEEL[3]   = { 200, 100, 80 };
    static const uint8_t KNOCK_EXPLORER[3] = { 200, 200, 80 };
    g_mouseId = 0;
    g_packetLen = 3;
    tryKnock(KNOCK_WHEEL);
    uint8_t id = readId(false);
    if (id == 3)
    {
        g_mouseId = 3;
        g_packetLen = 4;
        tryKnock(KNOCK_EXPLORER);
        uint8_t id2 = readId(true);
        if (id2 == 4) g_mouseId = 4;
    }
    SerialPrintf("MOUSE: negotiated protocol id=%u (%u-byte packets)\n", g_mouseId, g_packetLen);
    MouseCmd(0xF3);   // 100 samples/sec
    MouseCmd(100);
    MouseCmd(0xE8);   // 4 counts/mm
    MouseCmd(0x03);
}

static bool SynRawQuery(unsigned slot, uint8_t query, uint8_t (&r)[3])
{
    if (!SynQuery(query, r)) return false;
    for (int i = 0; i < 3; ++i) g_synRaw[slot][i] = r[i];
    g_synRawValid |= uint8_t(1u << slot);
    return true;
}

// Identify and capability queries only (no mode change).
static bool SynapticsQueryAll(SynapticsCaps& caps)
{
    uint8_t r[3];
    g_synRawValid = 0;
    if (!SynRawQuery(0, SynQueryIdentify, r)) { g_synReason = "identify query failed"; return false; }
    g_synId = SynapticsDecodeIdentify(r);
    if (!g_synId.valid) { g_synReason = "not a Synaptics pad"; return false; }
    if (!SynRawQuery(1, SynQueryCapabilities, r)) { g_synReason = "capabilities query failed"; return false; }
    caps = SynapticsDecodeCaps(r, g_synId);
    g_synCaps = caps;
    if (!caps.valid) { g_synReason = "capabilities invalid"; return false; }
    if (caps.extRequests() >= 1 && SynRawQuery(2, SynQueryExtCap, r)) caps.ext = SynapticsWord(r);
    if (caps.extRequests() >= 4 && SynRawQuery(3, SynQueryExtCap0C, r)) caps.ext0c = SynapticsWord(r);
    g_synCaps = caps;
    // Coordinate range for the clickpad button areas (Linux synaptics_resolution).
    uint8_t mx[3], mn[3];
    const bool haveMax = caps.maxCoords() && SynRawQuery(5, SynQueryMaxCoords, mx);
    const bool haveMin = caps.minCoords() && SynRawQuery(6, SynQueryMinCoords, mn);
    g_synRange = SynapticsDecodeRange(haveMax ? mx : nullptr, haveMin ? mn : nullptr);
    return true;
}

static bool SynapticsTryEnable(uint8_t* requested=nullptr)
{
    uint8_t r[3];
    g_synModeReadback = 0;
    SynapticsCaps caps;
    if (!SynapticsQueryAll(caps)) return false;
    const uint8_t mode = SynapticsModeByte(caps);
    if(requested)*requested=mode;
    if (!SynSetMode(mode)) { g_synReason = "mode set failed"; (void)SynSetMode(0); return false; }
    if (!SynRawQuery(4, SynQueryModes, r)) { g_synReason = "modes query failed"; (void)SynSetMode(0); return false; }
    g_synModeReadback = r[2];
    if (!(r[2] & SynModeAbsolute)) { g_synReason = "absolute mode not confirmed"; (void)SynSetMode(0); return false; }
    g_synMode = mode;
    {
        const auto lockFlags = IrqSpinLockAcquire(&g_synLock);
        auto cfg = g_synGesture.Config();
        SynapticsSetButtonAreas(cfg, g_synRange, caps.clickpad());
        g_synGesture.SetConfig(cfg);
        IrqSpinLockRelease(&g_synLock, lockFlags);
    }
    // Advanced gesture mode (image-sensor pads): W=2 packets then report the
    // second finger, used for click-drag with the moving finger. Linux
    // synaptics_set_advanced_gesture_mode: sliced 0x03, then F3 0xC8.
    g_synAgm = caps.agm() && SynSpecial(0x03) && AuxCommand(0xF3) && AuxCommand(0xC8);
    g_synReason = caps.extended() ? "active" : "active (no W: two-finger scroll unavailable)";
    SerialPrintf("MOUSE: Synaptics %u.%u model %u caps=0x%06x ext=0x%06x ext0c=0x%06x clickpad=%u agm=%u mode=0x%02x\n",
                 g_synId.major, g_synId.minor, g_synId.model, caps.caps, caps.ext, caps.ext0c,
                 caps.clickpad() ? 1u : 0u, g_synAgm ? 1u : 0u, mode);
    SerialPrintf("MOUSE: Synaptics range x %d..%d y %d..%d (%s) button strip y<%d split x=%d\n",
                 g_synRange.xMin, g_synRange.xMax, g_synRange.yMin, g_synRange.yMax,
                 g_synRange.reportedMax ? "reported" : "nominal",
                 g_synGesture.Config().buttonTopY, g_synGesture.Config().buttonSplitX);
    return true;
}

static void ConfigureSynapticsPackets()
{
    g_mouseId = 0;
    g_packetLen = 6;
    g_packetIdx = 0;
    g_synActive = true;
}

static void MouseInitWithPath(Ps2AuxInitPath path)
{
    if (g_mouseInit) return;
    struct InterruptGuard {
        uint64_t flags;
        InterruptGuard() { __asm__ volatile("pushfq; pop %0; cli":"=r"(flags)::"memory"); }
        ~InterruptGuard() { if(flags & (1ull<<9)) __asm__ volatile("sti":::"memory"); }
    } guard; // command-byte responses must not be consumed by IRQ1
    struct DiagnosticAttempt {
        Ps2AuxInitPath path;
        Ps2AuxInitSnapshot snapshot;
        bool enabled;
        ~DiagnosticAttempt() {
            if(!enabled)return;
            const auto flags=IrqSpinLockAcquire(&g_auxInitLock);
            (path==Ps2AuxInitPath::Module?g_auxDiagnostics.module:g_auxDiagnostics.direct)=snapshot;
            __atomic_add_fetch(&g_auxInitRevision,1,__ATOMIC_RELAXED);
            IrqSpinLockRelease(&g_auxInitLock,flags);
        }
    } diagnostic{path,{},DellNormalInputDiagnostics()};
    auto& sample=diagnostic.snapshot;
    __atomic_store_n(&g_auxDiagnosticsEnabled,diagnostic.enabled,__ATOMIC_RELAXED);

    const auto readCpuid = [](uint32_t leaf, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(0));
    };
    g_vmmouseYUp = VmwarePlatformPresent(readCpuid);
    bool vmPortPlatform = g_vmmouseYUp;
    if (!vmPortPlatform && VmwarePortPlatformPresent(readCpuid)) {
        // QEMU also offers a virtio tablet and a plain PS/2 mouse. Keep
        // its existing input selection unless the VM requests VMMouse.
        char setting[3]{};
        const uint32_t size = FwCfgReadFile("opt/brook/vmmouse", setting, sizeof(setting));
        vmPortPlatform = setting[0] == '1' && (size == 1 || (size == 2 && setting[1] == 0));
    }
    if (vmPortPlatform && VmMouseCall(vmmouse::GetVersion, 0).b == vmmouse::Magic)
        VmMouseCall(vmmouse::Command, vmmouse::Disable);

    SerialPuts("MOUSE: initialising PS/2 auxiliary device\n");
    sample.controllerStatus=inb(0x64);
    if (sample.controllerStatus == 0xff) {
        sample.stage=Ps2AuxInitStage::NoController;
        KPuts("MOUSE: no PS/2 controller (status 0xff); mouse unavailable\n");
        return;
    }

    // Flush any stale bytes
    for (unsigned i=0;i<32 && (inb(0x64)&1);++i) (void)inb(0x60);

    // Enable the auxiliary (mouse) port on the 8042 controller first.
    CtrlCmd(0xA8);

    // Read current config byte, set bit 1 (enable IRQ12), clear bit 5 (enable aux clock).
    CtrlCmd(0x20);           // Read command byte
    const bool hadConfig=WaitReadMs(100);
    uint8_t cfg = inb(0x60);
    sample.configBefore={hadConfig,cfg};
    SerialPrintf("MOUSE: 8042 config byte = 0x%x\n", cfg);
    cfg |=  0x02;            // Enable IRQ12 (auxiliary interrupt)
    cfg &= ~0x20;            // Enable auxiliary clock
    sample.configWritten=cfg;
    CtrlCmd(0x60);           // Write command byte
    WaitWrite();
    outb(0x60, cfg);

    // Reset mouse: 0xFF via the auxiliary port; the device answers 0xFA (ACK),
    // then 0xAA (self-test passed) and 0x00 (device ID). No byte within
    // 200 ms means no auxiliary device; the self-test itself may take
    // seconds on a touchpad (bounded by time, ps2_aux_reset.h).
    struct KernelPs2Io {
        uint8_t In(uint16_t port) { return inb(port); }
        void Out(uint16_t port, uint8_t value) { outb(port, value); }
        uint64_t NowMs() { return ApicTickCount(); }
        void Pause() { __asm__ volatile("pause"); }
    } io;
    const Ps2AuxResetOutcome reset = Ps2AuxResetDevice(io);
    sample.reset=reset;
    sample.stage=Ps2AuxInitStage::ResetFailed;
    SerialPrintf("MOUSE: reset response: result=%u self-test=0x%x id=0x%x\n",
                 static_cast<unsigned>(reset.result), reset.selfTest, reset.deviceId);
    if (reset.result == Ps2AuxReset::NoDevice) {
        Ps2AuxDisable(io);
        KPrintf("MOUSE: no PS/2 auxiliary device (no reset reply); mouse unavailable\n");
        return;
    }
    if (reset.result != Ps2AuxReset::Ok) {
        Ps2AuxDisable(io);
        KPrintf("MOUSE: self-test failed (response=0x%x%s); mouse unavailable\n",
                reset.selfTest, reset.result == Ps2AuxReset::Timeout ? ", timeout" : "");
        return;
    }

    // Use default settings
    MouseCmd(0xF6);

    // Synaptics absolute mode (two-finger scroll) when the pad identifies as
    // Synaptics; anything else, or any failed step, keeps the relative path.
    g_synActive = false;
    if (g_synWanted && SynapticsTryEnable(&sample.modeRequested)) ConfigureSynapticsPackets();
    else NegotiateRelative(&sample);
    sample.synaptics=g_synReason;
    sample.absolute=g_synActive;
    sample.rawValid=g_synRawValid;
    sample.modeReadback=g_synModeReadback;
    for(unsigned i=0;i<MouseTouchpadRawReplies;++i)
        for(unsigned j=0;j<3;++j)sample.raw[i][j]=g_synRaw[i][j];
    sample.packetBytes=g_packetLen;
    sample.protocolId=g_mouseId;

    // Enable data reporting — this is critical: without it, the mouse
    // generates no data (and thus no IRQ12).
    sample.reporting=MouseCmd(0xF4);

    // Re-read config to confirm IRQ12 is enabled
    CtrlCmd(0x20);
    const bool hadReadback=WaitReadMs(100);
    uint8_t cfgAfter = inb(0x60);
    sample.configAfter={hadReadback,cfgAfter};
    SerialPrintf("MOUSE: 8042 config after init = 0x%x\n", cfgAfter);

    // Flush any residual data from init
    for (unsigned i=0;i<32 && (inb(0x64)&1);++i) (void)inb(0x60);

    // Keep the negotiated PS/2 parser ready for fallback.
    g_vmmouseActive = !g_synActive && vmPortPlatform && vmmouse::Start(VmMouseCall);
    if (vmPortPlatform)
        KPrintf("MOUSE: %s\n", g_vmmouseActive ? "VMMouse absolute pointer ready" : "relative PS/2 pointer");

    // Register with the input subsystem
    sample.registered=InputRegister(&g_mouseInputDev);

    // Install IRQ12 handler
    IdtInstallHandler(MOUSE_IRQ_VECTOR,
                      reinterpret_cast<void*>(MouseIrqHandler));
    IoApicUnmaskIrq(12, MOUSE_IRQ_VECTOR);

    g_mouseInit = true;
    sample.stage=Ps2AuxInitStage::IrqReady;
    KPuts("MOUSE: PS/2 mouse ready (IRQ12 → vector 44)\n");
}

extern "C" void MouseInit() { MouseInitWithPath(Ps2AuxInitPath::Module); }
void MouseInitDirect() { MouseInitWithPath(Ps2AuxInitPath::Direct); }

bool MouseIsAvailable()
{
    return g_mouseInit || __atomic_load_n(&g_usbMouseAvailable, __ATOMIC_ACQUIRE);
}

bool CursorTimingPending(uint64_t& sinceNs, uint64_t& ageNs, uint32_t& generation, uint64_t& sourceCpus)
{
    const auto flags = IrqSpinLockAcquire(&g_pointerPositionLock);
    const auto motion = g_cursorMotion;
    IrqSpinLockRelease(&g_pointerPositionLock, flags);
    uint64_t now;
    if (!motion.motions || !ReadStableElapsedClockNs(&now) ||
        !motion.activelyStalled(now, CursorTimingMode())) return false;
    sinceNs = motion.first.ns;
    ageNs = now - sinceNs;
    generation = motion.first.generation;
    sourceCpus = motion.sourceCpus;
    return true;
}

void MouseGetPositionTimed(int32_t* x, int32_t* y, CursorMotionBatch* timing)
{
    const auto flags=IrqSpinLockAcquire(&g_pointerPositionLock);
    if (x) *x = g_mouseX;
    if (y) *y = g_mouseY;
    if (timing) {
        *timing = g_cursorMotion;
        g_cursorMotion = {};
    }
    IrqSpinLockRelease(&g_pointerPositionLock,flags);
}

void MouseGetPosition(int32_t* x, int32_t* y)
{
    MouseGetPositionTimed(x, y, nullptr);
}

void MouseSetBounds(uint32_t maxX, uint32_t maxY)
{
    const auto flags=IrqSpinLockAcquire(&g_pointerPositionLock);
    g_maxX=maxX?maxX:1;g_maxY=maxY?maxY:1;
    const bool active=maxX && maxY;
    g_pointerOutputs[0]={0,0,g_maxX,g_maxY};
    g_pointerOutputCount=active?1:0;
    int32_t x=g_mouseX,y=g_mouseY;
    if(active)PlaceDesktopPointer(g_pointerOutputs,1,g_pointerPlaced,x,y);
    else {x=0;y=0;g_pointerPlaced=false;}
    if (g_mouseX != x || g_mouseY != y) g_cursorMotion = {};
    g_mouseX=x;g_mouseY=y;
    g_fractionX=g_fractionY=0;
    IrqSpinLockRelease(&g_pointerPositionLock,flags);
}

#if BROOK_MULTI_OUTPUT
void MouseSetOutputBounds(const brook::OutputRect* rects, uint32_t count)
{
    uint32_t n=0;
    brook::OutputRect kept[brook::OutputMax]={};
    int64_t right=0,bottom=0;
    for(uint32_t i=0;i<count && n<brook::OutputMax;++i){
        if(rects[i].empty() || rects[i].x<0 || rects[i].y<0)continue;
        kept[n++]=rects[i];
        if(rects[i].right()>right)right=rects[i].right();
        if(rects[i].bottom()>bottom)bottom=rects[i].bottom();
    }
    if(!n || right>0x7fffffff || bottom>0x7fffffff){
        MouseSetBounds(n?uint32_t(right):0,n?uint32_t(bottom):0);
        return;
    }
    const auto flags=IrqSpinLockAcquire(&g_pointerPositionLock);
    g_maxX=uint32_t(right);g_maxY=uint32_t(bottom);
    for(uint32_t i=0;i<n;++i)g_pointerOutputs[i]=kept[i];
    g_pointerOutputCount=n;
    int32_t x=g_mouseX,y=g_mouseY;
    PlaceDesktopPointer(kept,n,g_pointerPlaced,x,y);
    if (g_mouseX != x || g_mouseY != y) g_cursorMotion = {};
    g_mouseX=x;g_mouseY=y;
    g_fractionX=g_fractionY=0;
    IrqSpinLockRelease(&g_pointerPositionLock,flags);
}
#endif

static void MoveRelative(int32_t dx, int32_t dy, CursorReportStamp stamp)
{
    const uint32_t percent=WmGetAppliedScale();
    const auto flags=IrqSpinLockAcquire(&g_pointerPositionLock);
    if(g_motionScale!=percent){g_fractionX=g_fractionY=0;g_motionScale=percent;}
    const auto oldX = g_mouseX, oldY = g_mouseY;
    g_mouseX=AdvanceDesktopPointer(g_mouseX,dx,g_maxX,percent,g_fractionX);
    g_mouseY=AdvanceDesktopPointer(g_mouseY,dy,g_maxY,percent,g_fractionY);
    ClampPointerToOutputsLocked();
    if (g_mouseX != oldX || g_mouseY != oldY) g_cursorMotion.moved(stamp);
    IrqSpinLockRelease(&g_pointerPositionLock,flags);
}

void MouseMoveRelative(int32_t dx, int32_t dy)
{
    MoveRelative(dx, dy, {});
}

extern "C" void MouseMoveUsbRelative(int32_t dx, int32_t dy, const CursorReportStamp* stamp)
{
    MoveRelative(dx, dy, *stamp);
}

uint8_t MouseGetButtons()
{
    return g_buttons | __atomic_load_n(&g_usbMouseButtons, __ATOMIC_ACQUIRE);
}

void MouseSetPosition(int32_t x, int32_t y)
{
    const auto flags=IrqSpinLockAcquire(&g_pointerPositionLock);
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= static_cast<int32_t>(g_maxX)) x = static_cast<int32_t>(g_maxX) - 1;
    if (y >= static_cast<int32_t>(g_maxY)) y = static_cast<int32_t>(g_maxY) - 1;
    const auto oldX = g_mouseX, oldY = g_mouseY;
    g_mouseX = x;g_mouseY = y;
    ClampPointerToOutputsLocked();
    if (g_mouseX != oldX || g_mouseY != oldY) g_cursorMotion = {};
    g_fractionX=g_fractionY=0;
    IrqSpinLockRelease(&g_pointerPositionLock,flags);
}

void MouseSetButtons(uint8_t buttons)
{
    g_buttons = buttons;
}

void MouseSetUsbButtons(uint8_t buttons)
{
    __atomic_store_n(&g_usbMouseButtons, buttons, __ATOMIC_RELEASE);
}

void MouseSetUsbAvailable(bool available)
{
    __atomic_store_n(&g_usbMouseAvailable, available, __ATOMIC_RELEASE);
}

void MouseSetAvailable(bool available)
{
    g_mouseInit = available;
}

// Runtime switch: renegotiate the PS/2 device in absolute (Synaptics) or
// relative mode. IRQ1 and IRQ12 are masked and local interrupts disabled so no
// handler consumes command replies from port 0x60.
bool MouseTouchpadSet(bool synaptics)
{
    if (!g_mouseInit || __atomic_load_n(&g_vmmouseActive, __ATOMIC_ACQUIRE)) return false;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli":"=r"(flags)::"memory");
    IoApicMaskIrq(12);
    IoApicMaskIrq(1);
    (void)AuxCommand(0xF5);                      // stop reporting
    for (unsigned i = 0; i < 64 && (inb(0x64) & 1); ++i) (void)inb(0x60);
    g_synWanted = synaptics;
    const bool wasActive = g_synActive;
    g_synActive = false;
    g_packetIdx = 0;
    bool ok = true;
    if (synaptics && SynapticsTryEnable()) ConfigureSynapticsPackets();
    else {
        if (synaptics) ok = false;
        if (wasActive) (void)SynSetMode(0);       // back to relative PS/2
        if (!synaptics) g_synReason = "disabled";
        MouseCmd(0xF6);
        NegotiateRelative();
    }
    {
        const auto lockFlags = IrqSpinLockAcquire(&g_synLock);
        g_synGesture = SynapticsGesture(g_synGesture.Config());
        EmitTapSteps(g_synTap.Reset());
        g_synPhysButtons = 0;
        PublishTapDeadline();
        IrqSpinLockRelease(&g_synLock, lockFlags);
    }
    MouseCmd(0xF4);                              // resume reporting
    for (unsigned i = 0; i < 64 && (inb(0x64) & 1); ++i) (void)inb(0x60);
    g_packetIdx = 0;
    IoApicUnmaskIrq(1, KBD_IRQ_VECTOR);
    IoApicUnmaskIrq(12, MOUSE_IRQ_VECTOR);
    if (flags & (1ull << 9)) __asm__ volatile("sti":::"memory");
    return ok;
}

// Read-only diagnostic: pause reporting, rerun the identify/capability/modes
// queries and record the raw replies, then resume in the current mode.
bool MouseTouchpadProbe()
{
    if (!g_mouseInit || __atomic_load_n(&g_vmmouseActive, __ATOMIC_ACQUIRE)) return false;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli":"=r"(flags)::"memory");
    IoApicMaskIrq(12);
    IoApicMaskIrq(1);
    (void)AuxCommand(0xF5);
    for (unsigned i = 0; i < 64 && (inb(0x64) & 1); ++i) (void)inb(0x60);
    const char* reason = g_synReason;
    SynapticsCaps caps;
    bool ok = SynapticsQueryAll(caps);
    uint8_t r[3];
    if (ok) ok = SynRawQuery(4, SynQueryModes, r);
    if (g_synActive) g_synReason = reason;      // keep the live state's reason
    (void)AuxCommand(0xF4);
    for (unsigned i = 0; i < 64 && (inb(0x64) & 1); ++i) (void)inb(0x60);
    g_packetIdx = 0;
    IoApicUnmaskIrq(1, KBD_IRQ_VECTOR);
    IoApicUnmaskIrq(12, MOUSE_IRQ_VECTOR);
    if (flags & (1ull << 9)) __asm__ volatile("sti":::"memory");
    return ok;
}

bool MouseTouchpadSetSpeed(uint32_t percent)
{
    if (percent < uint32_t(SynapticsSpeedMin) || percent > uint32_t(SynapticsSpeedMax)) return false;
    const auto flags = IrqSpinLockAcquire(&g_synLock);
    auto cfg = g_synGesture.Config();
    cfg.speedPercent = int32_t(percent);
    g_synGesture.SetConfig(cfg);
    IrqSpinLockRelease(&g_synLock, flags);
    return true;
}
uint32_t MouseTouchpadSpeed() { return uint32_t(g_synGesture.Config().speedPercent); }

void MouseTouchpadSetTap(bool enabled)
{
    const auto flags = IrqSpinLockAcquire(&g_synLock);
    EmitTapSteps(g_synTap.SetEnabled(enabled));
    g_synGesture.SetTapDrag(false);
    PublishTapDeadline();
    IrqSpinLockRelease(&g_synLock, flags);
}
bool MouseTouchpadTap() { return g_synTap.Config().enabled; }

void MouseTouchpadSetNatural(bool natural)
{
    const auto flags = IrqSpinLockAcquire(&g_synLock);
    auto cfg = g_synGesture.Config();
    cfg.naturalScroll = natural;
    g_synGesture.SetConfig(cfg);
    IrqSpinLockRelease(&g_synLock, flags);
}

MouseTouchpadStatus MouseTouchpadGetStatus()
{
    MouseTouchpadStatus st{};
    st.wanted = g_synWanted;
    st.active = g_synActive;
    st.reason = g_synReason;
    st.identified = g_synId.valid;
    st.major = g_synId.major; st.minor = g_synId.minor; st.model = g_synId.model;
    st.caps = g_synCaps.caps; st.ext = g_synCaps.ext; st.ext0c = g_synCaps.ext0c;
    st.clickpad = g_synCaps.clickpad();
    st.mode = g_synMode; st.modeReadback = g_synModeReadback;
    st.packetLen = g_packetLen; st.relativeId = g_mouseId;
    st.packets = g_synPackets; st.resyncs = g_synResyncs; st.scrollTicks = g_synScrollTicks;
    for (int i = 0; i < 4; ++i) st.fingers[i] = g_synGesture.fingerHistogram[i];
    st.natural = g_synGesture.Config().naturalScroll;
    st.agm = g_synAgm;
    st.scrollLowZ = g_synGesture.scrollTicksLowZ;
    st.scrollRejected = g_synGesture.scrollRejected;
    st.gestureResets = g_synGesture.resets;
    st.speed = uint32_t(g_synGesture.Config().speedPercent);
    st.tap = g_synTap.Config().enabled;
    st.tapLeft = g_synTap.tapsLeft; st.tapRight = g_synTap.tapsRight;
    st.tapDrags = g_synTap.drags; st.tapDoubles = g_synTap.doubleTaps;
    st.tapRejectedPhysical = g_synTap.rejectedPhysical;
    st.tapRejectedPalm = g_synTap.rejectedPalm;
    st.tapRejectedPhantom = g_synTap.rejectedPhantom;
    st.clicksLeft = g_synGesture.clicksLeft; st.clicksRight = g_synGesture.clicksRight;
    st.clicksRightArea = g_synGesture.clicksRightArea; st.clicksTwoFinger = g_synGesture.clicksTwoFinger;
    st.clicksThumbLeft = g_synGesture.clicksThumbLeft;
    st.clicksStalePos = g_synGesture.clicksStalePos; st.clicksNoPos = g_synGesture.clicksNoPos;
    st.xMin = g_synRange.xMin; st.xMax = g_synRange.xMax; st.yMin = g_synRange.yMin; st.yMax = g_synRange.yMax;
    st.rangeReportedMax = g_synRange.reportedMax; st.rangeReportedMin = g_synRange.reportedMin;
    st.softButtons = g_synGesture.Config().softButtons;
    st.buttonTopY = g_synGesture.Config().buttonTopY; st.buttonSplitX = g_synGesture.Config().buttonSplitX;
    st.traceOn = g_synTraceOn; st.traceTotal = g_synTraceTotal;
    st.rawValid = g_synRawValid;
    for (int i = 0; i < MouseTouchpadRawReplies; ++i) for (int j = 0; j < 3; ++j) st.raw[i][j] = g_synRaw[i][j];
    return st;
}

void MouseTouchpadTraceStart()
{
    const auto flags = IrqSpinLockAcquire(&g_synLock);
    g_synTraceTotal = 0;
    g_synTraceStartMs = ApicTickCount();
    g_synTraceOn = true;
    IrqSpinLockRelease(&g_synLock, flags);
}

MouseTouchpadTraceView MouseTouchpadTraceStop()
{
    // Taking the lock orders this after any packet being recorded; with the
    // trace off nothing writes the ring, so the caller may read it unlocked.
    const auto flags = IrqSpinLockAcquire(&g_synLock);
    g_synTraceOn = false;
    MouseTouchpadTraceView v{};
    v.entries = g_synTrace;
    v.capacity = MouseTouchpadTraceCapacity;
    v.total = g_synTraceTotal;
    v.count = v.total < v.capacity ? v.total : v.capacity;
    v.first = v.total < v.capacity ? 0 : v.total % v.capacity;
    IrqSpinLockRelease(&g_synLock, flags);
    return v;
}

} // namespace brook
