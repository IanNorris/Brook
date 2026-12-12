#include "debug_paired_helper_policy.h"

#include <cassert>
#include <initializer_list>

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
    // Remote shell origin persists after the command context ends. A new
    // regular root process or typed local shell has neither remote origin.
    assert(ScopedHelperRemoteOrigin(true,false,0));
    assert(ScopedHelperRemoteOrigin(false,true,0));
    assert(ScopedHelperRemoteOrigin(false,false,12));
    assert(!ScopedHelperRemoteOrigin(false,false,0));
    const auto legacyUpdate=PairedHelperImageKind("/boot/HWRTXUP.ELF");
    const auto pairedUpdate=PairedHelperImageKind("/boot/HWRTXUP2.ELF");
    const auto pairedBulk=PairedHelperImageKind("/boot/HWBULKZ2.ELF");
    const auto legacyBulk=PairedHelperImageKind("/boot/HWBULKZ.ELF");
    assert(pairedUpdate==PairedHelperImage::Update2 && pairedBulk==PairedHelperImage::Bulk2);
    assert(PairedHelperImageKind("/boot/HWBULK2.ELF")==PairedHelperImage::Profile2);
    assert(HelperSuite(legacyUpdate,false)==BrookBridgeV3DeviceIdentitySuite);
    assert(HelperSuite(pairedUpdate,false)==0);
    assert(PairedHelperStatusLaunch("/boot/HWRTXUP2.ELF",2,"--status"));
    const char* args[]={"receiver","boot","transaction","put",nullptr};
    using Action=ScopedHelperAction;
    assert(!ScopedHelperStickIoctl(Action::Denied,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_RW));
    assert(!ScopedHelperStickIoctl(Action::Denied,BROOK_IOCTL_BOOT_STICK_DISARM,0));
    assert(ScopedHelperStickIoctl(Action::Update,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_RW));
    assert(ScopedHelperStickIoctl(Action::Update,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_READBACK));
    assert(ScopedHelperStickIoctl(Action::Status,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_RO));
    assert(!ScopedHelperStickIoctl(Action::Status,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_RW));
    assert(ScopedHelperStickIoctl(Action::Confirm,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_RW));
    assert(!ScopedHelperStickIoctl(Action::Confirm,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_READBACK));
    assert(!ScopedHelperStickIoctl(Action::Confirm,BROOK_IOCTL_BOOT_STICK_STORE_OPEN,0));
    assert(!ScopedHelperStickIoctl(Action::Update,BROOK_IOCTL_BOOT_STICK_LOADER_PROMOTE,0));
    const auto legacy=BrookBridgeV3OperatorSuite,paired=BrookBridgeV3DeviceIdentitySuite;
    assert(HelperLaunchAction(legacyUpdate,legacy,true,3,args,true)==Action::Update);
    assert(HelperLaunchAction(legacyUpdate,legacy,true,3,args,false)==Action::Denied);
    assert(HelperLaunchAction(legacyUpdate,paired,true,3,args,true)==Action::Denied);
    assert(HelperLaunchAction(pairedUpdate,legacy,true,3,args,true)==Action::Denied);
    assert(HelperLaunchAction(pairedUpdate,paired,true,3,args,true)==Action::Update);
    args[1]="--status";
    assert(HelperLaunchAction(legacyUpdate,legacy,true,2,args,false)==Action::Status);
    assert(HelperLaunchAction(pairedUpdate,paired,true,2,args,false)==Action::Status);
    assert(HelperLaunchAction(pairedUpdate,0,true,2,args,false)==Action::Denied);
    args[1]="--confirm";
    assert(HelperLaunchAction(legacyUpdate,legacy,true,2,args,false)==Action::Confirm);
    assert(HelperLaunchAction(pairedUpdate,paired,true,2,args,false)==Action::Denied);
    assert(HelperLaunchAction(legacyUpdate,0,true,2,args,false)==Action::Denied);
    for(const char* alternate : {"--store","--pin","--feature-stage","--loaderx","--promote-loader-hex"}) {
        args[3]=alternate;
        assert(HelperLaunchAction(legacyUpdate,legacy,true,4,args,true)==Action::Denied);
        assert(HelperLaunchAction(pairedUpdate,paired,true,4,args,true)==Action::Denied);
    }
    {   // promote-loader: identity (read-only) and the signed promotion request.
        static char chunk[209], other[209];
        for(unsigned i=0;i<208;++i){chunk[i]="0123456789abcdef"[i%16];other[i]='a';}
        const char* identity[]={"receiver","--loader-identity",nullptr};
        const char* readLog[]={"receiver","--read","LOADER.TXT",nullptr};
        assert(HelperLaunchAction(legacyUpdate,legacy,true,3,readLog,false)==Action::Status);
        assert(HelperLaunchAction(pairedUpdate,paired,true,3,readLog,false)==Action::Status);
        for(const char* path : {"HALT.TXT","loader.txt","LOADER.TXT/..","/EFI/BOOT/BOOTX64.EFI","SET.BIN"}) {
            readLog[2]=path;
            assert(HelperLaunchAction(legacyUpdate,legacy,true,3,readLog,false)==Action::Denied);
        }
        const char* list[]={"receiver","--list","/",nullptr};
        assert(HelperLaunchAction(legacyUpdate,legacy,true,3,list,false)==Action::Denied);
        assert(HelperLaunchAction(legacyUpdate,legacy,true,2,identity,false)==Action::Status);
        assert(HelperLaunchAction(pairedUpdate,paired,true,2,identity,false)==Action::Status);
        assert(HelperLaunchAction(legacyBulk,legacy,true,2,identity,false)==Action::Denied);
        const char* promote[]={"receiver","--promote-loader-hex",chunk,other,nullptr};
        assert(HelperLaunchAction(legacyUpdate,legacy,true,4,promote,false)==Action::LoaderPromote);
        assert(HelperLaunchAction(pairedUpdate,paired,true,4,promote,false)==Action::Denied);
        assert(HelperLaunchAction(legacyUpdate,legacy,true,3,promote,false)==Action::Denied);
        assert(HelperLaunchAction(legacyUpdate,0,true,4,promote,false)==Action::Denied);
        chunk[5]='A';
        assert(HelperLaunchAction(legacyUpdate,legacy,true,4,promote,false)==Action::Denied);
        chunk[5]='5'; chunk[207]=0;
        assert(HelperLaunchAction(legacyUpdate,legacy,true,4,promote,false)==Action::Denied);
        chunk[207]='f';
        static char longer[210]; for(unsigned i=0;i<209;++i)longer[i]='0';
        promote[3]=longer;
        assert(HelperLaunchAction(legacyUpdate,legacy,true,4,promote,false)==Action::Denied);
        using A=Action;
        assert(ScopedHelperStickIoctl(A::LoaderPromote,BROOK_IOCTL_BOOT_STICK_LOADER_PROMOTE,0));
        assert(ScopedHelperStickIoctl(A::LoaderPromote,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_RO));
        assert(ScopedHelperStickIoctl(A::LoaderPromote,BROOK_IOCTL_BOOT_STICK_DISARM,0));
        assert(!ScopedHelperStickIoctl(A::LoaderPromote,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_RW));
        assert(!ScopedHelperStickIoctl(A::LoaderPromote,BROOK_IOCTL_BOOT_STICK_ARM,BROOK_BOOT_STICK_READBACK));
        assert(!ScopedHelperStickIoctl(A::LoaderPromote,BROOK_IOCTL_BOOT_STICK_STORE_OPEN,0));
        assert(!ScopedHelperStickIoctl(A::Status,BROOK_IOCTL_BOOT_STICK_LOADER_PROMOTE,0));
        assert(!ScopedHelperStickIoctl(A::Confirm,BROOK_IOCTL_BOOT_STICK_LOADER_PROMOTE,0));
    }
    // A signed EFI candidate staged beside the default loader (stage-loader).
    args[3]="--loader";
    assert(HelperLaunchAction(legacyUpdate,legacy,true,4,args,true)==Action::Update);
    assert(HelperLaunchAction(pairedUpdate,paired,true,4,args,true)==Action::Update);
    assert(HelperLaunchAction(legacyUpdate,legacy,true,4,args,false)==Action::Denied);
    assert(HelperLaunchAction(legacyUpdate,paired,true,4,args,true)==Action::Denied);
    assert(HelperLaunchAction(legacyBulk,legacy,true,4,args,true)==Action::Denied);
    for(const char* action : {"put","frame","framez"}) {
        args[3]=action;
        assert(HelperLaunchAction(legacyBulk,legacy,true,4,args,true)==Action::Bulk);
        assert(HelperLaunchAction(pairedBulk,paired,true,4,args,true)==Action::Bulk);
        assert(HelperLaunchAction(pairedBulk,legacy,true,4,args,true)==Action::Denied);
        assert(HelperLaunchAction(legacyBulk,paired,true,4,args,true)==Action::Denied);
    }
    args[3]="getz";
    assert(HelperLaunchAction(legacyBulk,legacy,true,5,args,true)==Action::Bulk);
    assert(HelperLaunchAction(pairedBulk,paired,true,5,args,true)==Action::Bulk);
    args[3]="disk";
    assert(HelperLaunchAction(legacyBulk,legacy,true,4,args,true)==Action::Denied);
    assert(HelperLaunchAction(pairedBulk,paired,true,4,args,true)==Action::Denied);
    const DebugPairedGrant launch{4,7,{11}};
    const DebugPairedGrant absent{};
    assert(!absent.Current(4,7,7,true));                         // no paired launch
    assert(!launch.Current(4,7,7,false));                        // locally disabled
    assert(!launch.Current(4,7,0,true));                         // checked volume lost
    assert(!launch.Current(4,8,8,true));                         // wrong volume
    assert(launch.Current(4,7,7,true));                          // enabled enrollment
    assert(!launch.Current(5,7,7,true));                         // revoke/re-enroll
    assert(!launch.Current(4,7,7,false));                        // existing helper refused
    args[1]="--status"; // static authorization is independent of paired revocation
    assert(HelperLaunchAction(legacyUpdate,legacy,true,2,args,false)==Action::Status);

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
