#include <cassert>
#include "nv_glass_refusal.h"

int main()
{
    using namespace brook;
    using Reason=NvGlassRefusal;
    assert(NvGlassHeadRefusal(false,true,true,true,true,false,false,false)==Reason::None);
    assert(NvGlassHeadRefusal(true,false,false,true,true,false,false,false)==Reason::HeadFailed);
    assert(NvGlassHeadRefusal(false,false,true,true,true,false,false,false)==Reason::HeadOff);
    assert(NvGlassHeadRefusal(false,true,false,true,true,false,false,false)==Reason::PresenterOff);
    assert(NvGlassHeadRefusal(false,true,true,false,true,false,false,false)==Reason::HeadUnmapped);
    assert(NvGlassHeadRefusal(false,true,true,true,false,false,false,false)==Reason::CeUnavailable);
    assert(NvGlassHeadRefusal(false,true,true,true,false,true,false,false)==Reason::CeStopping);
    assert(NvGlassHeadRefusal(false,true,true,true,false,false,true,false)==Reason::CeVerification);
    assert(NvGlassHeadRefusal(false,true,true,true,false,false,false,true)==Reason::CeQuarantined);

    assert(!NvGlassHeadsCovered(NvGlassRequiredHeads(3,0),2)); // failed head0 blocks rearm
    assert(NvGlassHeadsCovered(NvGlassRequiredHeads(3,1),2)); // intentionally blanked head0
    assert(NvGlassHeadsCovered(NvGlassRequiredHeads(2,0),2)); // head0 removed from layout
    assert(NvGlassHeadsCovered(NvGlassRequiredHeads(3,0),3)); // failed head is ready again
    assert(!NvGlassHeadsCovered(NvGlassRequiredHeads(3,3),3)); // no lit head
    assert(NvGlassCanLog(0,1,10000));
    assert(!NvGlassCanLog(1,10000,10000));
    assert(NvGlassCanLog(1,10001,10000));
    assert(!NvGlassCanLog(300,200,10000));
}
