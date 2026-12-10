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
    NvGlassCaptureHistory<2> primary, secondary;
    constexpr uint64_t base=0x1000;
    auto& region=secondary.privateRegions[1];
    region={base,11,1,40,6,4,32,{2,1,3,2},true};
    // Draw and retirement receipts are independent. A reattach or dismiss
    // cannot make a stale slot available to a raw physical reader.
    secondary.Completed(1,11,1,7,7,0);
    secondary.Reset();
    assert(region.Occupies(base-4,8));
    assert(region.Occupies(base+127,1));
    assert(!region.Occupies(base+128,1));
    assert(!region.Occupies(base-8,8));
    assert(!primary.privateRegions[1].Occupies(base,128));
    assert(!secondary.CanReplacePrivate(1,{base+4,12,1,41,6,4,32}));
    secondary.CleanPrivate(1,base,5,4,32);
    assert(region.generation==11);

    // Copy a crop from the secondary head into a wider composite. The mask
    // clips in head coordinates and keeps neighbouring pixels and padding.
    uint32_t image[5][12];
    for(auto& row:image)for(auto& pixel:row)pixel=0x123456;
    region.Mask(&image[1][6],4,3,12,3,0);
    for(unsigned y=0;y<5;++y)for(unsigned x=0;x<12;++x)
        assert(image[y][x]==((y==2 || y==3) && (x==6 || x==7) ? 0xff000000u : 0x123456u));
    const auto previous=region;
    region={base,12,2,42,6,4,32,{1,0,1,4},false};
    assert(!(region==previous) && region.Occupies(base,128));
    secondary.CleanPrivate(1,base,6,4,32);
    assert(!region.Occupies(base,128));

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
