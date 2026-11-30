#include "session_lock.h"
#include "input.h"
#include "boot_timing_runtime.h"
#include "serial.h"
#include "scheduler.h"
#include "process.h"
#include "spinlock.h"

namespace brook {

extern "C" void InputMarkPointerIngress(uint8_t type)
{
    BootTimingPointerMark(BootPointerEvent::Ingress, type);
}

static uint64_t g_inputSequence = 0, g_inputDrops = 0;
uint64_t InputNextSequence(bool dropped) {
    if(dropped)__atomic_add_fetch(&g_inputDrops,1,__ATOMIC_RELAXED);
    return __atomic_add_fetch(&g_inputSequence,1,__ATOMIC_ACQ_REL);
}
uint64_t InputLatestSequence() { return __atomic_load_n(&g_inputSequence,__ATOMIC_ACQUIRE); }
uint64_t InputDroppedEvents() { return __atomic_load_n(&g_inputDrops,__ATOMIC_ACQUIRE); }

// ---------------------------------------------------------------------------
// Input waiter list — processes blocked waiting for events
// ---------------------------------------------------------------------------

static constexpr uint32_t WAITER_MAX = INPUT_MAX_WAITERS;
static Process* g_waiters[WAITER_MAX];
static volatile uint32_t g_waiterCount = 0;
static IrqSpinLock g_waiterLock;

void InputAddWaiter(Process* proc)
{
    if (!proc) return;
    uint64_t flags = IrqSpinLockAcquire(&g_waiterLock);
    uint32_t n = g_waiterCount;
    if (n < WAITER_MAX)
    {
        // Avoid duplicates
        bool found = false;
        for (uint32_t i = 0; i < n; ++i)
            if (g_waiters[i] == proc) { found = true; break; }
        if (!found)
        {
            g_waiters[n] = proc;
            g_waiterCount = n + 1;
        }
    }
    IrqSpinLockRelease(&g_waiterLock, flags);
}

void InputRemoveWaiter(Process* proc)
{
    if (!proc) return;
    uint64_t flags = IrqSpinLockAcquire(&g_waiterLock);
    uint32_t n = g_waiterCount;
    for (uint32_t i = 0; i < n; ++i)
    {
        if (g_waiters[i] == proc)
        {
            g_waiters[i] = g_waiters[n - 1];
            g_waiters[n - 1] = nullptr;
            g_waiterCount = n - 1;
            break;
        }
    }
    IrqSpinLockRelease(&g_waiterLock, flags);
}

void InputWakeWaiters()
{
    uint64_t flags = IrqSpinLockAcquire(&g_waiterLock);
    uint32_t n = g_waiterCount;
    if (n == 0)
    {
        IrqSpinLockRelease(&g_waiterLock, flags);
        return;
    }

    // Snapshot and clear the waiter list under the lock, then release
    // before calling SchedulerUnblock (which may itself take locks).
    Process* snap[WAITER_MAX];
    for (uint32_t i = 0; i < n; ++i)
    {
        snap[i] = g_waiters[i];
        g_waiters[i] = nullptr;
        __atomic_store_n(&snap[i]->pendingWakeup, 1, __ATOMIC_RELEASE);
    }
    g_waiterCount = 0;
    IrqSpinLockRelease(&g_waiterLock, flags);

    for (uint32_t i = 0; i < n; ++i)
        SchedulerUnblock(snap[i]);
}

// ---------------------------------------------------------------------------
// Input device registry
// ---------------------------------------------------------------------------

static InputDevice* g_inputDevices[INPUT_MAX_DEVICES];
static uint32_t     g_inputDeviceCount = 0;
static bool         g_inputReady = false;

void InputInit()
{
    g_inputDeviceCount = 0;
    g_inputReady = true;
    SerialPuts("INPUT: subsystem initialised\n");
}

bool InputRegister(InputDevice* dev)
{
    if (!dev || !dev->ops)
    {
        SerialPuts("INPUT: null device or ops\n");
        return false;
    }

    if (g_inputDeviceCount >= INPUT_MAX_DEVICES)
    {
        SerialPuts("INPUT: device table full\n");
        return false;
    }

    // Initialise ring buffer.
    dev->head = 0;
    dev->tail = 0;

    g_inputDevices[g_inputDeviceCount++] = dev;
    SerialPrintf("INPUT: registered '%s' (%u total)\n",
                 dev->ops->name ? dev->ops->name : "?",
                 g_inputDeviceCount);
    return true;
}

// The bridge's injector is a kernel virtual device. Keep its seat provenance
// out of the per-event ABI the existing hardware modules use.
static InputDevice* g_remoteInput;

bool InputRegisterRemote(InputDevice* dev)
{
    __atomic_store_n(&g_remoteInput, dev, __ATOMIC_RELEASE);
    return InputRegister(dev);
}

bool InputPollEvent(InputEvent* out)
{
    return !SessionLocked() && InputPollSeatEvent(out, nullptr);
}

bool InputPollSeatEvent(InputEvent* out, bool* localSeat)
{
    if (!localSeat && SessionLocked()) return false;
    // Round-robin across devices so no single device starves others.
    for (uint32_t i = 0; i < g_inputDeviceCount; ++i)
    {
        InputDevice* dev = g_inputDevices[i];

        // If the driver has a poll callback, call it first.
        if (dev->ops->poll)
            dev->ops->poll(dev);

        if (InputDevicePop(dev, out)) {
            if (localSeat) *localSeat = dev != __atomic_load_n(&g_remoteInput, __ATOMIC_ACQUIRE);
            return true;
        }
    }
    return false;
}

InputEvent InputWaitEvent()
{
    InputEvent ev{};
    while (!InputPollEvent(&ev))
        __asm__ volatile("hlt"); // sleep until next interrupt
    return ev;
}

bool InputHasEvents()
{
    for (uint32_t i = 0; i < g_inputDeviceCount; ++i)
    {
        if (__atomic_load_n(&g_inputDevices[i]->head, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&g_inputDevices[i]->tail, __ATOMIC_ACQUIRE))
            return true;
    }
    return false;
}

} // namespace brook
