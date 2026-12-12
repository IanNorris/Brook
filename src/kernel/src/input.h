#pragma once

#include <stdint.h>
#include "../../shared/wm_input_abi.h"

// Generic input device interface.
//
// Abstracts keyboard (and future mouse/gamepad) hardware behind a
// common API so higher layers don't care whether input comes from PS/2,
// USB HID, or virtio-input.
//
// Each input driver creates an InputDevice and calls InputRegister().
// The kernel's keyboard subsystem (keyboard.h) consumes events from
// all registered input devices.
//
// Event model:
//   - Key press/release events carry a HID-style scan code and ASCII.
//   - A small per-device ring buffer queues events between IRQ and consumer.

namespace brook {

// Input event types.
enum class InputEventType : uint8_t {
    KeyPress        = 0,
    KeyRelease      = 1,
    MouseMove       = 2,
    MouseButtonDown = 3,
    MouseButtonUp   = 4,
    MouseScroll     = 5,   // scanCode=int8 dy (up positive), ascii=int8 dx (right positive);
                           // deltaY/deltaX = the same in 1/120 ticks (up/right positive),
                           // finer than a tick for a touchpad: an event may carry
                           // fine motion with no whole tick (scanCode = ascii = 0)
    MouseRelativeMove = 6, // raw signed motion, independent of cursor clamping
};

// The kernel assigns the source when it dequeues the event. Drivers and
// callers that construct events directly do not confer local authority.
enum class InputOrigin : uint8_t { Unknown, LocalDevice, Synthetic };

// A single input event.
struct InputEvent {
    InputEventType type;
    uint8_t  scanCode;   // Hardware scan code (driver-dependent)
    char     ascii;      // Translated ASCII character (0 if non-printable)
    uint8_t  modifiers;  // Bitmask of active modifiers at event time
    int32_t  deltaX, deltaY; // screen convention: right/down positive
    uint8_t scrollFlags; // MouseScroll only: BROOK_WM_SCROLL_FINGER / BROOK_WM_SCROLL_END
    InputOrigin origin; // formerly padding, preserves the input-module ABI
    uint16_t textCodepoint; // non-ASCII decoded key text for native consumers
    uint64_t sequence; // assigned when published to the device queue
};

static_assert(sizeof(InputEvent) == 24);
static_assert(__builtin_offsetof(InputEvent, textCodepoint) == 14);
static_assert(__builtin_offsetof(InputEvent, sequence) == 16);

// Whole ticks remain available to legacy clients and captured games.
inline bool InputHasScrollTicks(const InputEvent& event)
{
    return event.scanCode || event.ascii;
}

// Modifier bits.
static constexpr uint8_t INPUT_MOD_LSHIFT   = (1 << 0);
static constexpr uint8_t INPUT_MOD_RSHIFT   = (1 << 1);
static constexpr uint8_t INPUT_MOD_CTRL     = (1 << 2);
static constexpr uint8_t INPUT_MOD_ALT      = (1 << 3);
static constexpr uint8_t INPUT_MOD_CAPSLOCK = (1 << 4);
static constexpr uint8_t INPUT_MOD_SUPER    = (1 << 5);
static constexpr uint8_t INPUT_MOD_ALTGR    = (1 << 6);
// Local-only bookkeeping on Super release after an ingress shortcut.
static constexpr uint8_t INPUT_MOD_FLIGHT_CHORD = (1 << 7);

static constexpr uint8_t INPUT_MOD_SHIFT = (INPUT_MOD_LSHIFT | INPUT_MOD_RSHIFT);

// Extended scan codes (E0-prefixed keys). Values >= 0x80 avoid
// collision with base scan code set 1.
static constexpr uint8_t SC_EXT_UP     = 0x80;
static constexpr uint8_t SC_EXT_DOWN   = 0x81;
static constexpr uint8_t SC_EXT_LEFT   = 0x82;
static constexpr uint8_t SC_EXT_RIGHT  = 0x83;
static constexpr uint8_t SC_EXT_HOME   = 0x84;
static constexpr uint8_t SC_EXT_END    = 0x85;
static constexpr uint8_t SC_EXT_INSERT = 0x86;
static constexpr uint8_t SC_EXT_DELETE = 0x87;
static constexpr uint8_t SC_EXT_PGUP   = 0x88;
static constexpr uint8_t SC_EXT_PGDN   = 0x89;

// Super/Windows keys (PS/2 E0 5B/5C, USB GUI modifiers). Values are the evdev
// KEY_LEFTMETA/KEY_RIGHTMETA codes, which the USB path already uses for its
// other non-typing keys; set-1 0x7D/0x7E are otherwise unused here.
static constexpr uint8_t SC_LSUPER = 125;
static constexpr uint8_t SC_RSUPER = 126;

// Per-device event ring buffer size (must be power of 2).
static constexpr uint32_t INPUT_RING_SIZE = 64;

// Forward declaration.
struct InputDevice;

// Operations provided by an input driver.
struct InputDeviceOps {
    // Human-readable driver name (e.g. "ps2_kbd", "usb_kbd").
    const char* name;

    // Poll for events (optional; nullptr if interrupt-driven).
    // Called periodically by the input subsystem.
    void (*poll)(InputDevice* dev);
};

// An input device instance.
// Drivers allocate this (static or kmalloc) and call InputRegister().
struct InputDevice {
    const InputDeviceOps* ops;

    // Ring buffer — written by driver (ISR), read by consumer.
    InputEvent ring[INPUT_RING_SIZE];
    volatile uint32_t head;  // Next write index (ISR)
    volatile uint32_t tail;  // Next read index (consumer)

    // Driver-private data.
    void* priv;
};

// Maximum number of registered input devices.
static constexpr uint32_t INPUT_MAX_DEVICES = 8;

// ---------------------------------------------------------------------------
// Input subsystem API (kernel side)
// ---------------------------------------------------------------------------

// Initialise the input subsystem.  Call once at boot.
extern "C" void InputInit();

// Register an input device.  Returns true on success.
extern "C" bool InputRegister(InputDevice* dev);
extern "C" bool InputFlightRecorderKey(InputDevice* dev, InputEvent* event);
// For events constructed by the debug bridge. No module ABI export.
bool InputRegisterSynthetic(InputDevice* dev);

// Dequeue the next event from any registered device.
// Returns true if an event was available, false if all queues are empty.
extern "C" bool InputPollEvent(InputEvent* out);
bool InputPollSeatEvent(InputEvent* out, bool* localSeat);

// Blocking: spin until an event is available, then return it.
extern "C" InputEvent InputWaitEvent();

// Check if any input device has queued events.
extern "C" bool InputHasEvents();

// ---------------------------------------------------------------------------
// Waiter support — processes blocked waiting for input events
// ---------------------------------------------------------------------------

// Maximum number of processes that can block on input simultaneously.
static constexpr uint32_t INPUT_MAX_WAITERS = 8;

// Add the current process as a waiter (call BEFORE SchedulerBlock).
void InputAddWaiter(struct Process* proc);

// Remove a process from the waiter list (called on wakeup or cancel).
void InputRemoveWaiter(struct Process* proc);

// Wake all waiting processes. Called from ISR after pushing events.
// Safe to call from ISR context (SchedulerUnblock is ISR-safe since
// all scheduler lock holders have interrupts disabled).
extern "C" void InputWakeWaiters();

// ---------------------------------------------------------------------------
// Driver-side helpers — call from ISR or driver code to enqueue events
// ---------------------------------------------------------------------------

// Also records failed publication so capture can fail safely on lost input.
extern "C" uint64_t InputNextSequence(bool dropped);
extern "C" void InputMarkPointerIngress(uint8_t type);
uint64_t InputLatestSequence();
// Events from local devices only (not the bridge): display-idle activity.
uint64_t InputLatestLocalSequence();
uint64_t InputDroppedEvents();
// Only the authenticated bridge's button ingress records this latch. Its
// publication precedes the input event becoming readable by the compositor.
bool InputPushManagedPrimary(InputDevice* device,const InputEvent& event);
bool InputManagedPrimaryHeld(uint64_t pressSequence);

// Push an event into a device's ring buffer.
// Safe to call from ISR context.  Uses atomic stores so that the
// consumer (on another CPU) sees a consistent head/tail.
inline bool InputDevicePush(InputDevice* dev, const InputEvent& ev, uint64_t* managedPrimary=nullptr)
{
    uint32_t head = __atomic_load_n(&dev->head, __ATOMIC_RELAXED);
    uint32_t next = (head + 1) & (INPUT_RING_SIZE - 1);
    if (next == __atomic_load_n(&dev->tail, __ATOMIC_ACQUIRE)) {
        InputNextSequence(true);
        if (managedPrimary) __atomic_store_n(managedPrimary,0u,__ATOMIC_RELEASE);
        return false;
    }
    dev->ring[head] = ev;
    dev->ring[head].sequence = InputNextSequence(false);
    if (managedPrimary) __atomic_store_n(managedPrimary,
        ev.type==InputEventType::MouseButtonDown?dev->ring[head].sequence:0u,__ATOMIC_RELEASE);
#ifndef BROOK_HOST_TEST
    if (ev.type >= InputEventType::MouseMove) InputMarkPointerIngress(static_cast<uint8_t>(ev.type));
#endif
    __atomic_store_n(&dev->head, next, __ATOMIC_RELEASE);
    return true;
}

// Pop an event from a device's ring buffer.
// Returns true if an event was dequeued.
inline bool InputDevicePop(InputDevice* dev, InputEvent* out)
{
    uint32_t tail = __atomic_load_n(&dev->tail, __ATOMIC_RELAXED);
    if (tail == __atomic_load_n(&dev->head, __ATOMIC_ACQUIRE)) return false;
    *out = dev->ring[tail];
    __atomic_store_n(&dev->tail, (tail + 1) & (INPUT_RING_SIZE - 1), __ATOMIC_RELEASE);
    return true;
}

} // namespace brook
