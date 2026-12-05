#include "nv_ce_present_api.h"
#include "nv_glass_capture.h"
#include <cassert>

using namespace brook;

namespace {
unsigned kicks;
int completion;
int Kick(const NvCeJob&, uint64_t* bytes, uint32_t* ticket)
{
    *bytes=64;
    *ticket=++kicks;
    return 1;
}
int Wait(uint32_t ticket, uint32_t)
{
    assert(ticket==kicks);
    return completion;
}
}

int main()
{
    NvGlassCaptureHistory<3> history;
    assert(history.Newest(3,7,0)==-1);
    history.Completed(0,42,110,7,7,0);
    history.Completed(1,42,115,7,7,0);
    assert(history.Newest(3,7,0)==1);
    // A queued image may have a newer stamp than the displayed front.
    assert(history.Front(0,3,42,7,0)==0);
    assert(history.Front(0,3,43,7,0)==-1);
    assert(history.Front(0,3,42,8,0)==-1);
    assert(history.Front(0,3,42,7,1)==-1);
    assert(history.Front(-1,3,42,7,0)==-1);
    assert(history.Front(3,3,42,7,0)==-1);
    assert(history.slots[1].tick==115 && history.slots[1].epoch==42);
    assert(history.Newest(3,8,0)==-1);
    assert(history.Newest(3,7,1)==-1);
    history.Invalidate(1);
    history.Completed(1,43,120,7,7,1);
    history.Completed(2,43,120,7,8,0);
    assert(history.Newest(3,7,0)==0);
    const auto old=history.slots[0].order;
    history.Reset();
    assert(history.Newest(3,7,0)==-1);
    history.Completed(0,44,125,7,7,0);
    assert(history.slots[0].order>old);
    assert(history.Newest(4,7,0)==-1);

    NvGlassDirectCaptureHold offer;
    assert(offer.Begin(1,5));
    assert(offer.Holds(1,5) && !offer.Holds(0,5) && !offer.Holds(1,4));
    offer.Retired(0);
    assert(offer.Holds(1,5));
    offer.Retired(1);
    assert(!offer.Holds(1,5));
    assert(offer.Begin(0,4));
    offer.Retired(-1);
    offer.Retired(1);
    assert(offer.Holds(0,4) && !offer.Holds(0,5) && !offer.Begin(0,5));

    const NvCeOps ops{Kick,Wait};
    NvCeReadback readback;
    readback.SetOps(&ops);
    uint64_t bytes=0;
    assert(readback.Copy({},&bytes,20)==0);
    assert(readback.pending==1 && readback.RetirePending()==0);
    assert(readback.Copy({},&bytes,20)==0 && kicks==1);
    completion=1;
    assert(readback.RetirePending()==1 && !readback.pending);
    assert(readback.Copy({},&bytes,20)==1 && bytes==64 && kicks==2);
    completion=0;
    assert(readback.Copy({},&bytes,20)==0 && readback.pending==3);
    completion=-1;
    assert(readback.RetirePending()==-1 && !readback.pending);
    assert(!readback.Available() && readback.Copy({},&bytes,20)==0 && kicks==3);
}
