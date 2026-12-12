#include "flight_recorder_runtime.h"
#include "kernel_constinit.h"
#include "flight_recorder_hotkey.h"
#include "session_lock.h"
#include "input.h"
#include "boot_timing_runtime.h"
#include "dell_input_diagnostics.h"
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
static uint64_t g_managedPrimarySequence = 0;
bool InputPushManagedPrimary(InputDevice* device,const InputEvent& event)
{
    if (event.scanCode || (event.type!=InputEventType::MouseButtonDown &&
                           event.type!=InputEventType::MouseButtonUp))return false;
    return InputDevicePush(device,event,&g_managedPrimarySequence);
}
bool InputManagedPrimaryHeld(uint64_t pressSequence)
{
    return pressSequence && __atomic_load_n(&g_managedPrimarySequence,__ATOMIC_ACQUIRE)==pressSequence;
}
uint64_t InputNextSequence(bool dropped) {
    if(dropped)__atomic_add_fetch(&g_inputDrops,1,__ATOMIC_RELAXED);
    return __atomic_add_fetch(&g_inputSequence,1,__ATOMIC_ACQ_REL);
}
uint64_t InputLatestSequence() { return __atomic_load_n(&g_inputSequence,__ATOMIC_ACQUIRE); }
uint64_t InputDroppedEvents() { return __atomic_load_n(&g_inputDrops,__ATOMIC_ACQUIRE); }
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
static uint64_t g_localInputSequence;
uint64_t InputLatestLocalSequence() { return __atomic_load_n(&g_localInputSequence,__ATOMIC_ACQUIRE); }
#endif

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

struct RegisteredInput {
    InputDevice* device;
    InputOrigin origin;
    FlightRecorderHotkey flightHotkey;
};
BROOK_CONSTINIT static RegisteredInput g_inputDevices[INPUT_MAX_DEVICES]{};
static uint32_t g_inputDeviceCount;
static IrqSpinLock g_inputRegistryLock;

void InputInit()
{
    __atomic_store_n(&g_inputDeviceCount, 0, __ATOMIC_RELEASE);
    SerialPuts("INPUT: subsystem initialised\n");
}

static bool RegisterInput(InputDevice* dev, InputOrigin origin)
{
    if (!dev || !dev->ops)
    {
        SerialPuts("INPUT: null device or ops\n");
        return false;
    }

    const auto flags = IrqSpinLockAcquire(&g_inputRegistryLock);
    const auto count = __atomic_load_n(&g_inputDeviceCount, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (g_inputDevices[i].device != dev) continue;
        const bool same = g_inputDevices[i].origin == origin;
        IrqSpinLockRelease(&g_inputRegistryLock, flags);
        return same;
    }
    if (count == INPUT_MAX_DEVICES)
    {
        IrqSpinLockRelease(&g_inputRegistryLock, flags);
        SerialPuts("INPUT: device table full\n");
        return false;
    }

    dev->head = 0;
    dev->tail = 0;
    g_inputDevices[count] = {dev, origin, {}};
    __atomic_store_n(&g_inputDeviceCount, count + 1, __ATOMIC_RELEASE);
    IrqSpinLockRelease(&g_inputRegistryLock, flags);
    SerialPrintf("INPUT: registered '%s' (%u total)\n",
                 dev->ops->name ? dev->ops->name : "?", count + 1);
    return true;
}

bool InputRegister(InputDevice* dev)
{
    return RegisterInput(dev, InputOrigin::LocalDevice);
}

// Only hardware ingress calls this, before publication into the seat queue.
extern "C" bool InputFlightRecorderKey(InputDevice* dev, InputEvent* event)
{
    if (!FlightRecorderActive() || !event) return false;
    const auto count = __atomic_load_n(&g_inputDeviceCount, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; ++i) {
        auto& source = g_inputDevices[i];
        if (source.device == dev)
            return source.flightHotkey.Key(true, source.origin, SessionLocked(), *event, FlightRecorderRequestSave);
    }
    return false;
}

bool InputRegisterSynthetic(InputDevice* dev)
{
    return RegisterInput(dev, InputOrigin::Synthetic);
}

bool InputPollEvent(InputEvent* out)
{
    return !SessionLocked() && InputPollSeatEvent(out, nullptr);
}

bool InputPollSeatEvent(InputEvent* out, bool* localSeat)
{
    if (!localSeat && SessionLocked()) return false;
    const auto count = __atomic_load_n(&g_inputDeviceCount, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto& source = g_inputDevices[i];
        if (source.device->ops->poll)
            source.device->ops->poll(source.device);
        if (InputDevicePop(source.device, out))
        {
            out->origin = source.origin;
#if defined(BROOK_GENERIC_INSTALL)
            MouseAuxSeatDelivered(source.device);
#endif
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
            if (source.origin == InputOrigin::LocalDevice)
                __atomic_add_fetch(&g_localInputSequence, 1, __ATOMIC_RELEASE);
#endif
            if (source.origin != InputOrigin::LocalDevice) out->modifiers &= ~INPUT_MOD_FLIGHT_CHORD;
            if (localSeat) *localSeat = source.origin == InputOrigin::LocalDevice;
            return true;
        }
    }
    out->origin = InputOrigin::Unknown;
    if (localSeat) *localSeat = false;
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
    const auto count = __atomic_load_n(&g_inputDeviceCount, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto* dev = g_inputDevices[i].device;
        if (__atomic_load_n(&dev->head, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&dev->tail, __ATOMIC_ACQUIRE))
            return true;
    }
    return false;
}

} // namespace brook
