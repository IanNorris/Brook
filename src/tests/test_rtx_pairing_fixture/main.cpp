#include <cassert>
#include "rtx_pairing_fixture.h"

using namespace brook;

int main()
{
    const char good[3]{'1','\n',0}, extra[3]{'1','\n','x'}, wrong[3]{'0','\n',0};
    assert(RtxPairingFixtureOptIn(good,2));
    assert(!RtxPairingFixtureOptIn(good,0) && !RtxPairingFixtureOptIn(wrong,2) &&
           !RtxPairingFixtureOptIn(extra,3));

    RtxPairingFixtureInput input;
    input.Initialize(100);
    InputEvent event{};
    event.type=InputEventType::KeyPress;
    event.origin=InputOrigin::LocalDevice;
    event.modifiers=INPUT_MOD_CTRL | INPUT_MOD_ALT;
    event.scanCode=0x43;
    event.sequence=100;
    assert(!RtxPairingFixtureSeatAction(true,input,event,true));
    event.sequence=101;
    assert(!RtxPairingFixtureSeatAction(false,input,event,true));
    event.type=InputEventType::KeyRelease;
    event.sequence=102;
    assert(!input.Receipt(event,true));
    event.type=InputEventType::KeyPress;
    event.origin=InputOrigin::Synthetic;
    event.sequence=103;
    assert(!input.Receipt(event,true));
    event.type=InputEventType::KeyRelease;
    event.origin=InputOrigin::LocalDevice;
    event.sequence=104;
    assert(!input.Receipt(event,true));
    event.type=InputEventType::KeyPress;
    event.sequence=105;
    assert(!input.Receipt(event,true));
    event.sequence=106;
    assert(!input.Receipt(event,true));
    event.type=InputEventType::KeyRelease;
    event.sequence=107;
    assert(!input.Receipt(event,false));
    assert(input.Receipt(event,true));
    assert(!input.Receipt(event,true));
    event.sequence=108;
    assert(!input.Receipt(event,true));

    NvCeRect rect{};
    assert(RtxPairingFixtureLayer(3840,2160,rect));
    assert(rect.x0==1664 && rect.y0==984 && rect.x1==2176 && rect.y1==1176);
    assert(!RtxPairingFixtureLayer(639,320,rect));
    assert(!RtxPairingFixtureLayer(3840,9000,rect));
}
