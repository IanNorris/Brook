#pragma once

#include "../../shared/brook_paired_helper.h"

namespace brook {

enum class PairedHelperImage : uint8_t { None, Update, Profile, Bulk };
inline PairedHelperImage PairedHelperImageKind(const char* path) {
    constexpr const char* names[]={"/BOOT/HWRTXUP.ELF","/BOOT/HWBULK.ELF","/BOOT/HWBULKZ.ELF"};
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

inline bool PairedHelperStatusLaunch(const char* path,unsigned argc,const char* argument) {
    if(argc!=2 || !argument || PairedHelperImageKind(path)!=PairedHelperImage::Update)return false;
    constexpr char status[]="--status";
    for(unsigned i=0;i<sizeof(status);++i)
        if(argument[i]!=status[i])return false;
    return true;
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
