#include "nv_dark_capture.h"
#include "../../shared/brook_debug_frame.h"
#include <cassert>
#include <cstdio>

using namespace brook;

int main()
{
    constexpr uint32_t both = 3;
    // Lit display: the ordinary scanout/retained paths.
    assert(DarkCaptureDecision(both, 0, false, false) == DarkCapture::Visible);
    assert(DarkCaptureDecision(1, 0, true, false) == DarkCapture::Visible);
    // Dell backlight off: no NV head is blanked, the scanout capture is
    // unchanged (the panel is only unlit; scanout continues).
    assert(DarkCaptureDecision(both, 0, false, false) == DarkCapture::Visible);
    // A desktop capture with any head in standby composes in software.
    assert(DarkCaptureDecision(both, 1, false, false) == DarkCapture::Compose);
    assert(DarkCaptureDecision(both, 2, false, false) == DarkCapture::Compose);
    assert(DarkCaptureDecision(both, both, false, false) == DarkCapture::Compose);
    // An explicit head: only its own state matters; dark means no exact pixels.
    assert(DarkCaptureDecision(1, 2, true, false) == DarkCapture::Visible);
    assert(DarkCaptureDecision(2, 2, true, false) == DarkCapture::Refuse);
    // Pairing-exact captures never substitute a composed frame.
    assert(DarkCaptureDecision(both, 1, false, true) == DarkCapture::Refuse);
    // An out-of-range explicit head requests nothing; the retained path refuses it.
    assert(DarkCaptureDecision(0, both, true, false) == DarkCapture::Visible);
    static_assert(BROOK_DEBUG_FRAME_SOURCE_COMPOSED_DARK == 9, "ABI: new source value appended");
    std::puts("test_nv_dark_capture: ok");
}
