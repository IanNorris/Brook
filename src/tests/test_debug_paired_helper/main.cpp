#include "debug_paired_helper_policy.h"

#include <cassert>

using namespace brook;

int main()
{
    static_assert(sizeof(BrookPairedHelperRequest)==40);
    static_assert(sizeof(BrookPairedHelperStreams)==136);
    assert(PairedHelperImageKind("/boot/HWRTXUP.ELF")==PairedHelperImage::Update);
    assert(PairedHelperImageKind("/BOOT/HWBULKZ.ELF")==PairedHelperImage::Bulk);
    assert(PairedHelperImageKind("/boot/HWBULK.ELF")==PairedHelperImage::Profile);
    assert(PairedHelperImageKind("/tmp/HWRTXUP.ELF")==PairedHelperImage::None);
    assert(PairedHelperImageKind("/boot/HWRTXUP.ELF/extra")==PairedHelperImage::None);
    static_assert(sizeof(BrookPairedStickStatus)==108);
    assert(PairedHelperStatusLaunch("/boot/HWRTXUP.ELF",2,"--status"));
    assert(PairedHelperStatusLaunch("/BOOT/HWRTXUP.ELF",2,"--status"));
    assert(!PairedHelperStatusLaunch("/boot/HWBULKZ.ELF",2,"--status"));
    assert(!PairedHelperStatusLaunch("/tmp/HWRTXUP.ELF",2,"--status"));
    assert(!PairedHelperStatusLaunch("/boot/HWRTXUP.ELF",3,"--status"));
    assert(!PairedHelperStatusLaunch("/boot/HWRTXUP.ELF",2,"--status-more"));
    assert(!PairedHelperStatusLaunch("/boot/HWRTXUP.ELF",2,"--confirm"));
    const DebugPairedGrant launch{4,7,{11}};
    const DebugPairedGrant absent{};
    assert(!absent.Current(4,7,7,true));                         // no paired launch
    assert(!launch.Current(4,7,7,false));                        // locally disabled
    assert(!launch.Current(4,7,0,true));                         // checked volume lost
    assert(!launch.Current(4,8,8,true));                         // wrong volume
    assert(launch.Current(4,7,7,true));                          // enabled enrollment
    assert(!launch.Current(5,7,7,true));                         // revoke/re-enroll
    assert(!launch.Current(4,7,7,false));                        // existing helper refused

    PairedHelperLifecycle helper;
    assert(!helper.Prepared() && !helper.Apply(BROOK_PAIRED_HELPER_CHECK,false));
    assert(!helper.Apply(BROOK_PAIRED_HELPER_STATUS,true)); // status cannot acquire a writer phase
    assert(!helper.Apply(BROOK_PAIRED_HELPER_AUTHENTICATE,true));
    assert(!helper.Apply(BROOK_PAIRED_HELPER_DISPATCH,true));
    assert(helper.Apply(BROOK_PAIRED_HELPER_PREPARE,true));
    assert(helper.Prepared() && !helper.Dispatched()); // idle listener owns a drain vote
    assert(helper.Apply(BROOK_PAIRED_HELPER_CHECK,false));
    assert(!helper.Apply(BROOK_PAIRED_HELPER_PREPARE,true));
    assert(!helper.Apply(BROOK_PAIRED_HELPER_DISPATCH,true));
    assert(helper.Apply(BROOK_PAIRED_HELPER_AUTHENTICATE,true));
    assert(!helper.Apply(BROOK_PAIRED_HELPER_AUTHENTICATE,true));
    assert(helper.Apply(BROOK_PAIRED_HELPER_DISPATCH,true));
    assert(helper.Dispatched() && !helper.Apply(BROOK_PAIRED_HELPER_DISPATCH,true));

    BrookPairedHelperRequest receiver{{1},{2},BrookBridgeV3Update,3,{}};
    BrookBridgeV3ClientHello hello{};
    hello.protocol=receiver.protocol;
    hello.operation=receiver.operation;
    hello.boot_id[0]=1;
    hello.transaction_id[0]=2;
    hello.operator_id[0]=11;
    assert(BrookPairedHelperCanDispatch(receiver));
    assert(BrookPairedHelperIdentity(receiver,launch,hello));
    hello.boot_id[15]=1;   // non-leading bytes bind the same boot as launch
    assert(!BrookPairedHelperIdentity(receiver,launch,hello));
    hello.boot_id[15]=0;
    hello.transaction_id[15]=1;
    assert(!BrookPairedHelperIdentity(receiver,launch,hello));
    hello.transaction_id[15]=0;
    hello.operator_id[31]=1;
    assert(!BrookPairedHelperIdentity(receiver,launch,hello));
    hello.operator_id[31]=0;
    hello.protocol=BrookBridgeV3Bulk;
    assert(!BrookPairedHelperIdentity(receiver,launch,hello));
    receiver.protocol=BrookBridgeV3Bulk;
    hello.operation=receiver.operation=1;
    assert(BrookPairedHelperIdentity(receiver,launch,hello) && BrookPairedHelperCanDispatch(receiver));
    for(uint8_t operation=2;operation<=5;++operation) {
        receiver.operation=operation;
        assert(!BrookPairedHelperCanDispatch(receiver));
        assert(!BrookPairedHelperIdentity(receiver,launch,hello));
        hello.operation=operation;
        assert(BrookPairedHelperIdentity(receiver,launch,hello));
    }
    receiver.operation=6;  // raw disk can never dispatch
    assert(!BrookPairedHelperCanDispatch(receiver) && !BrookPairedHelperSupported(receiver));
    receiver.protocol=BrookBridgeV3Store;
    receiver.operation=1;
    assert(!BrookPairedHelperCanDispatch(receiver) && !BrookPairedHelperSupported(receiver));
}
