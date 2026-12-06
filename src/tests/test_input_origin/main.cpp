#include "../../kernel/src/boot_timing_runtime.h"
#include "../../kernel/src/input.h"
#include <assert.h>

namespace brook {
extern "C" void SerialPuts(const char*) {}
extern "C" void SerialPrintf(const char*, ...) {}
void BootTimingPointerMark(BootPointerEvent, uint32_t) {}
void SchedulerUnblock(Process*) {}
}

int main()
{
    using namespace brook;
    const InputDeviceOps ops{"fixture", nullptr};
    InputDevice keyboard{};
    InputDevice touchpad{};
    InputDevice bridge{};
    keyboard.ops = touchpad.ops = bridge.ops = &ops;
    InputInit();
    assert(InputRegister(&keyboard));
    assert(InputRegister(&touchpad));
    assert(InputRegisterSynthetic(&bridge));
    assert(!InputRegister(&bridge));
    assert(!InputRegisterSynthetic(&keyboard));

    InputEvent event{};
    event.type = InputEventType::KeyPress;
    event.scanCode = 0x1c;
    assert(InputDevicePush(&keyboard, event));
    // Re-registering the same device does not discard queued input.
    assert(InputRegister(&keyboard));
    event.origin = InputOrigin::LocalDevice;
    assert(InputDevicePush(&bridge, event));

    InputEvent polled{};
    const auto physical = InputLatestLocalSequence();
    assert(InputHasEvents());
    assert(InputPollEvent(&polled));
    assert(polled.origin == InputOrigin::LocalDevice && polled.scanCode == 0x1c);
    assert(InputLatestLocalSequence() == physical + 1);
    const auto first = polled.sequence;
    assert(InputPollEvent(&polled));
    assert(polled.origin == InputOrigin::Synthetic && polled.scanCode == 0x1c);
    assert(InputLatestLocalSequence() == physical + 1);
    assert(polled.sequence > first);
    assert(!InputHasEvents());
    assert(!InputPollEvent(&polled) && polled.origin == InputOrigin::Unknown);

    event.type = InputEventType::MouseRelativeMove;
    event.deltaX = 3;
    event.deltaY = -2;
    event.origin = InputOrigin::Synthetic;
    assert(InputDevicePush(&touchpad, event));
    assert(InputLatestLocalSequence() == physical + 1);
    bool local = false;
    assert(InputPollSeatEvent(&polled, &local));
    assert(local && polled.origin == InputOrigin::LocalDevice &&
           polled.deltaX == 3 && polled.deltaY == -2 && InputLatestLocalSequence() == physical + 2);
    assert(!InputPollSeatEvent(&polled, &local) && !local && InputLatestLocalSequence() == physical + 2);
}
