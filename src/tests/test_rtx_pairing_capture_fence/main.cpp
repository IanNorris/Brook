#include "rtx_pairing_capture_fence.h"

#include <cassert>
#include <thread>

int main()
{
    {
        brook::RtxPairingCaptureFence capture;
        brook::RtxPairingSceneCapture ordinary, exact;
        assert(capture.TryScene(ordinary,true) && !ordinary.exact && capture.SceneCurrent(ordinary));
        const auto generation=capture.Begin(3);
        assert(generation && !capture.SceneCurrent(ordinary));
        assert(!capture.TryScene(exact,false)); // renderer and raw exports
        assert(capture.TryScene(exact,true) && exact.exact && exact.generation==generation);
        assert(capture.SceneCurrent(exact) && !capture.CanExport(generation));
        assert(capture.Dismiss(generation));
        assert(!capture.SceneCurrent(exact) && !capture.TryScene(exact,true));
        assert(capture.RetireHead(generation,0) && capture.RetireHead(generation,1));
        assert(capture.TryScene(ordinary,true) && !ordinary.exact);
        assert(!capture.SceneCurrent(exact));
        assert(capture.Begin(3) && !capture.SceneCurrent(ordinary) && !capture.SceneCurrent(exact));
    }
    brook::RtxPairingCaptureFence barrier;
    uint64_t initial, fresh;
    assert(barrier.TryStamp(initial) && initial == 0 && barrier.CanExport(initial));
    assert(!barrier.BeginAt(3,1) && barrier.CanExport(initial));
    assert(!barrier.Begin(0) && !barrier.Begin(4));
    const uint64_t opened = barrier.Begin(3);
    assert(opened && !barrier.TryStamp(fresh) && !barrier.CanExport(initial));
    assert(barrier.Holds(opened,true) && !barrier.Holds(opened,false) && !barrier.Holds(opened+1,true));
    assert(!barrier.Begin(3) && !barrier.RetireHead(opened,0));
    assert(barrier.Dismiss(opened) && barrier.Holds(opened,false) && !barrier.Holds(opened,true));
    // Neither a lease from before the sheet nor a new one may read the old
    // front immediately after hiding the sheet.
    assert(!barrier.CanExport(initial) && !barrier.CanExport(opened) && !barrier.TryStamp(fresh));
    assert(!barrier.RetireHead(opened,2) && !barrier.RetireHead(opened+1,0));
    assert(barrier.RetireHead(opened,0));
    assert(!barrier.BeginAt(1,opened));
    assert(!barrier.RetireHead(opened,0) && !barrier.TryStamp(fresh) && !barrier.CanExport(opened));
    assert(barrier.RetireHead(opened,1) && !barrier.Holds(opened,false));
    assert(barrier.TryStamp(fresh) && fresh == opened && barrier.CanExport(fresh));
    assert(!barrier.CanExport(initial));

    for (unsigned cycle = 0; cycle < 32; ++cycle) {
        const uint64_t next = barrier.Begin(3);
        assert(next && next != fresh && barrier.Dismiss(next));
        std::thread a([&] { assert(barrier.RetireHead(next,0)); });
        std::thread b([&] { assert(barrier.RetireHead(next,1)); });
        a.join();
        b.join();
        assert(!barrier.RetireHead(fresh,1) && !barrier.CanExport(fresh));
        assert(barrier.TryStamp(fresh) && fresh == next);
    }

    const uint64_t head1 = barrier.Begin(2);
    assert(head1 && barrier.Dismiss(head1));
    assert(!barrier.RetireHead(head1,0) && !barrier.CanExport(head1));
    assert(barrier.RetireHead(head1,1) && barrier.CanExport(head1));

    using namespace brook;
    assert(RtxPairingCaptureTryStamp(initial) && RtxPairingCaptureCanExport(initial));
    const uint64_t protectedCapture = g_rtxPairingCaptureFence.Begin(3);
    assert(protectedCapture && !RtxPairingCaptureCanExport(initial));
    assert(g_rtxPairingCaptureFence.Dismiss(protectedCapture) && !RtxPairingCaptureTryStamp(fresh));
    assert(g_rtxPairingCaptureFence.RetireHead(protectedCapture,1) && !RtxPairingCaptureTryStamp(fresh));
    assert(g_rtxPairingCaptureFence.RetireHead(protectedCapture,0));
    assert(RtxPairingCaptureTryStamp(fresh) && fresh == protectedCapture);
    assert(!RtxPairingCaptureCanExport(initial) && RtxPairingCaptureCanExport(fresh));
}
