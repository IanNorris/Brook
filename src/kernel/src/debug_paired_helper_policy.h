#pragma once

#include "../../shared/brook_paired_helper.h"
#include "../../shared/brook_boot_stick.h"

namespace brook {

enum class PairedHelperImage : uint8_t { None, Update, Profile, Bulk, Update2, Profile2, Bulk2 };
inline PairedHelperImage PairedHelperImageKind(const char* path) {
    constexpr const char* names[]={"/BOOT/HWRTXUP.ELF","/BOOT/HWBULK.ELF","/BOOT/HWBULKZ.ELF",
                                  "/BOOT/HWRTXUP2.ELF","/BOOT/HWBULK2.ELF","/BOOT/HWBULKZ2.ELF"};
    for(unsigned i=0;i<sizeof(names)/sizeof(names[0]);++i) {
        const char* actual=path;
        const char* expected=names[i];
        for(;;++actual,++expected) {
            const char upper=*actual>='a' && *actual<='z'?char(*actual-'a'+'A'):*actual;
            if(upper!=*expected)break;
            if(!upper)return PairedHelperImage(i+1);
        }
    }
    return PairedHelperImage::None;
}

inline PairedHelperImage HelperRole(PairedHelperImage image) {
    return image>=PairedHelperImage::Update2 ? PairedHelperImage(unsigned(image)-3) : image;
}

inline unsigned HelperSuite(PairedHelperImage image,bool coexistence) {
    if(image==PairedHelperImage::None)return 0;
    if(!coexistence && image>=PairedHelperImage::Update2)return 0;
    return coexistence && image<PairedHelperImage::Update2 ? BrookBridgeV3OperatorSuite :
                                                            BrookBridgeV3DeviceIdentitySuite;
}

inline bool HelperArgumentEquals(const char* actual,const char* expected) {
    if(!actual)return false;
    while(*actual && *actual==*expected){++actual;++expected;}
    return *actual==*expected;
}

inline bool PairedHelperStatusLaunch(const char* path,unsigned argc,const char* argument) {
    return argc==2 && HelperRole(PairedHelperImageKind(path))==PairedHelperImage::Update &&
           HelperArgumentEquals(argument,"--status");
}

enum class ScopedHelperAction : uint8_t { Denied, Status, Confirm, Update, Bulk, LoaderPromote };

// HWRTXUP --promote-loader-hex HEX HEX: one BrookRtxLoaderPromotion (208 bytes)
// as two 208-digit lowercase hex chunks (rtx_smoke_update.py promote-loader).
inline bool HelperPromotionChunk(const char* text) {
    if(!text)return false;
    unsigned n=0;
    for(;text[n];++n)
        if(n>=208 || !((text[n]>='0' && text[n]<='9') || (text[n]>='a' && text[n]<='f')))return false;
    return n==208;
}

inline bool ScopedHelperRemoteOrigin(bool authenticatedShell,bool inheritedShell,uint64_t job) {
    return authenticatedShell || inheritedShell || job;
}

inline bool ScopedHelperStickIoctl(ScopedHelperAction action,uint32_t request,uint64_t arm) {
    using A=ScopedHelperAction;
    // The kernel verifies the promotion's signature, boot and ESP binding.
    if(request==BROOK_IOCTL_BOOT_STICK_LOADER_PROMOTE)return action==A::LoaderPromote;
    if(request==BROOK_IOCTL_BOOT_STICK_DISARM)
        return action==A::Update || action==A::Confirm || action==A::Status || action==A::LoaderPromote;
    if(request!=BROOK_IOCTL_BOOT_STICK_ARM)return false;
    switch(action) {
    case A::Update: return arm==BROOK_BOOT_STICK_RW || arm==BROOK_BOOT_STICK_READBACK;
    case A::Confirm: return arm==BROOK_BOOT_STICK_RW;
    case A::Status: case A::LoaderPromote: return arm==BROOK_BOOT_STICK_RO;
    default: return false;
    }
}

inline ScopedHelperAction HelperLaunchAction(PairedHelperImage image,unsigned suite,bool coexistence,
                                            unsigned argc,const char* const* argv,bool transactionMatches) {
    using A=ScopedHelperAction;
    if(!suite || suite!=HelperSuite(image,coexistence))return A::Denied;
    const auto role=HelperRole(image);
    if(role==PairedHelperImage::Update) {
        if(argc==2 && HelperArgumentEquals(argv[1],"--status"))return A::Status;
        // Read-only: prints the boot ESP partition GUID from the gate status.
        if(argc==2 && HelperArgumentEquals(argv[1],"--loader-identity"))return A::Status;
        // Read-only: the loader's own breadcrumb (volume outcome), exact path only.
        if(argc==3 && HelperArgumentEquals(argv[1],"--read") &&
           (HelperArgumentEquals(argv[2],"LOADER.TXT") || HelperArgumentEquals(argv[2],"/LOADER.TXT")))
            return A::Status;
        if(argc==4 && suite==BrookBridgeV3OperatorSuite && HelperArgumentEquals(argv[1],"--promote-loader-hex") &&
           HelperPromotionChunk(argv[2]) && HelperPromotionChunk(argv[3]))
            return A::LoaderPromote;
        if(argc==2 && suite==BrookBridgeV3OperatorSuite && HelperArgumentEquals(argv[1],"--confirm"))
            return A::Confirm;
        // BOOT TRANSACTION [--loader]: a signed set, or a signed EFI candidate
        // staged beside the default loader (same RW + readback arms).
        if(argc==4 && !HelperArgumentEquals(argv[3],"--loader"))return A::Denied;
        return (argc==3 || argc==4) && transactionMatches ? A::Update : A::Denied;
    }
    if((argc!=4 && argc!=5) || !transactionMatches)return A::Denied;
    if(HelperArgumentEquals(argv[3],"put"))return argc==4 ? A::Bulk : A::Denied;
    if(role!=PairedHelperImage::Bulk)return A::Denied;
    if(HelperArgumentEquals(argv[3],"get") || HelperArgumentEquals(argv[3],"getz"))
        return argc==5 ? A::Bulk : A::Denied;
    return (HelperArgumentEquals(argv[3],"frame") || HelperArgumentEquals(argv[3],"framez")) ?
        A::Bulk : A::Denied;
}

struct DebugPairedGrant {
    uint64_t generation=0, volume=0;
    uint8_t operatorId[32]{};

    bool Current(uint64_t currentGeneration,uint64_t currentVolume,uint64_t checked,bool enabled) const {
        return enabled && generation && generation==currentGeneration &&
               volume && volume==currentVolume && volume==checked;
    }
};

inline bool BrookPairedHelperSupported(const BrookPairedHelperRequest& request) {
    return (request.protocol==BrookBridgeV3Update && request.operation==3) ||
           (request.protocol==BrookBridgeV3Bulk && request.operation>=1 && request.operation<=5);
}

inline bool BrookPairedHelperCanDispatch(const BrookPairedHelperRequest& request) {
    return (request.protocol==BrookBridgeV3Update && request.operation==3) ||
           (request.protocol==BrookBridgeV3Bulk && request.operation==1);
}

inline bool BrookPairedHelperIdentity(const BrookPairedHelperRequest& receiver,const DebugPairedGrant& grant,
                                     const BrookBridgeV3ClientHello& hello) {
    if(!BrookPairedHelperSupported(receiver) || hello.protocol!=receiver.protocol ||
       hello.operation!=receiver.operation)return false;
    unsigned difference=0;
    for(unsigned i=0;i<sizeof(receiver.boot);++i)difference|=hello.boot_id[i]^receiver.boot[i];
    for(unsigned i=0;i<sizeof(receiver.transaction);++i)difference|=hello.transaction_id[i]^receiver.transaction[i];
    for(unsigned i=0;i<sizeof(grant.operatorId);++i)difference|=hello.operator_id[i]^grant.operatorId[i];
    return difference==0;
}

class PairedHelperLifecycle {
    enum class Phase : uint8_t { Idle, Prepared, Authenticated, Dispatched };
    Phase phase_=Phase::Idle;

public:
    bool Apply(uint32_t operation,bool transition) {
        if(operation==BROOK_PAIRED_HELPER_CHECK)return phase_!=Phase::Idle;
        Phase before=Phase::Idle,after=Phase::Prepared;
        switch(operation) {
        case BROOK_PAIRED_HELPER_PREPARE: break;
        case BROOK_PAIRED_HELPER_AUTHENTICATE: before=Phase::Prepared;after=Phase::Authenticated;break;
        case BROOK_PAIRED_HELPER_DISPATCH: before=Phase::Authenticated;after=Phase::Dispatched;break;
        default:return false;
        }
        if(phase_!=before)return false;
        if(transition)phase_=after;
        return true;
    }
    bool Prepared() const { return phase_!=Phase::Idle; }
    bool Dispatched() const { return phase_==Phase::Dispatched; }
};

} // namespace brook
