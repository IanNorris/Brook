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
    InputDevice bridge{};
    keyboard.ops = bridge.ops = &ops;
    InputInit();
    assert(InputRegister(&keyboard));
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
    assert(InputHasEvents());
    assert(InputPollEvent(&polled));
    assert(polled.origin == InputOrigin::LocalDevice && polled.scanCode == 0x1c);
    const auto first = polled.sequence;
    assert(InputPollEvent(&polled));
    assert(polled.origin == InputOrigin::Synthetic && polled.scanCode == 0x1c);
    assert(polled.sequence > first);
    assert(!InputHasEvents());
    assert(!InputPollEvent(&polled) && polled.origin == InputOrigin::Unknown);
}
