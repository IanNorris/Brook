#include "update_slots.h"
#include "fs.h"
#include "memory.h"
#include "boot_payload.h"
#include "console.h"
#include "../../shared/update/payload.h"
#include "../../shared/update/executable.h"
#include "../../shared/update/recovery_guard.h"
#include "../../shared/update/guard_slot_health.h"
#include "../../shared/update/dell_slot_route.h"
namespace brook { namespace bootloader {
bool RecoveryGuardAllowsNormal(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,const char* identity) {
    UINTN an=0,bn=0;
    auto* a=ReadFile(image,bs,u"RECOVERY\\GUARD0.BIN",&an,BROOK_RECOVERY_GUARD_SIZE);
    auto* b=ReadFile(image,bs,u"RECOVERY\\GUARD1.BIN",&bn,BROOK_RECOVERY_GUARD_SIZE);
    const bool allowed=BrookRecoveryGuardAllowsNormal(a,an,b,bn,identity);
    if(a)FreePages(bs,reinterpret_cast<EFI_PHYSICAL_ADDRESS>(a),an);
    if(b)FreePages(bs,reinterpret_cast<EFI_PHYSICAL_ADDRESS>(b),bn);
    return allowed;
}
static bool Pair(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,const uint8_t* r,
                 uint8_t*& kernel,UINTN& kb,uint8_t*& initrd,UINTN& ib,unsigned recovery=0) {
    const unsigned slot=BrookUpdateGet32(r+16);
    kb=BrookUpdateGet64(r+24);ib=BrookUpdateGet64(r+32);
    kernel=ReadFile(image,bs,recovery==2?u"RECOV2\\KERNEL.ELF":recovery?u"RECOVERY\\KERNEL.ELF":slot==2?u"UPDATES\\C\\KERNEL.ELF":slot==1?u"UPDATES\\B\\KERNEL.ELF":u"UPDATES\\A\\KERNEL.ELF",&kb,BROOK_UPDATE_KERNEL_MAX,kb);
    if(!kernel)return false;
    initrd=ReadFile(image,bs,recovery==2?u"RECOV2\\INITRD.IMG":recovery?u"RECOVERY\\INITRD.IMG":slot==2?u"UPDATES\\C\\INITRD.IMG":slot==1?u"UPDATES\\B\\INITRD.IMG":u"UPDATES\\A\\INITRD.IMG",&ib,BROOK_UPDATE_INITRD_MAX,ib);
    uint8_t kh[32],ih[32];BrookUpdateHash(kernel,kb,kh);
    if(initrd)BrookUpdateHash(initrd,ib,ih);
    if (initrd && BrookUpdateEqual(kh, r + 40, 32) && BrookUpdateEqual(ih, r + 72, 32) &&
        ExpandBootPayload(bs, kernel, kb, BootPayloadKind::Kernel, BROOK_UPDATE_KERNEL_MAX) &&
        BrookUpdateExecutable(kernel, kb) &&
        ExpandBootPayload(bs, initrd, ib, BootPayloadKind::Initrd, BROOK_UPDATE_INITRD_MAX)) return true;
    if(initrd)FreePages(bs,reinterpret_cast<EFI_PHYSICAL_ADDRESS>(initrd),ib);
    FreePages(bs,reinterpret_cast<EFI_PHYSICAL_ADDRESS>(kernel),kb);
    kernel=nullptr;initrd=nullptr;return false;
}
static bool LoadRecovery(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,
                      uint8_t*& kernel,UINTN& kb,uint8_t*& initrd,UINTN& ib,unsigned which) {
    kernel=nullptr;initrd=nullptr;kb=0;ib=0;
    UINTN n=0;
    auto* record=ReadFile(image,bs,which==2?u"RECOV2\\SELECT.BIN":u"RECOVERY\\SELECT.BIN",&n,128);
    if(!record)return false;
    const bool valid=n==128 && BrookUpdateRecordValid(record) && BrookUpdateGet32(record+16)<2;
    const bool result=valid && Pair(image,bs,record,kernel,kb,initrd,ib,which);
    FreePages(bs,reinterpret_cast<EFI_PHYSICAL_ADDRESS>(record),n);
    return result;
}
bool LoadRecoveryPair(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,
                      uint8_t*& kernel,UINTN& kb,uint8_t*& initrd,UINTN& ib) {
    return LoadRecovery(image,bs,kernel,kb,initrd,ib,1);
}
bool LoadAlternateRecoveryPair(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,
                      uint8_t*& kernel,UINTN& kb,uint8_t*& initrd,UINTN& ib) {
    return LoadRecovery(image,bs,kernel,kb,initrd,ib,2);
}
static BootGuardSlot SlotKey(const uint8_t (&record)[128]) {
    if(!BrookUpdateRecordValid(record))return {};
    BootGuardSlot selection{};
    selection.generation=BrookUpdateGet64(record+8);
    selection.slot=BrookUpdateGet32(record+16);
    BrookUpdateHash(record,sizeof(record),selection.selectorDigest);
    return selection;
}

static bool ReadSlotHealth(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,const char* identity,
                           GuardSlotHealth& health, bool third=false) {
    if(!identity)return true;
    UINTN bytes=0;
    constexpr unsigned length=GuardSlotCount*GuardSlotSectorBytes;
    FileReadState state{};
    auto* data=ReadFile(image,bs,third?u"RECOVERY\\BOOTST3.BIN":u"RECOVERY\\BOOTSTAT.BIN",&bytes,length,0,&state);
    // An older provisioning attempt could leave a zero-length placeholder.
    if(!data)return !third && (state == FileReadState::Missing || state == FileReadState::Empty);

    struct SlotFile {
        const uint8_t* data;
        bool read(unsigned index,uint8_t* output) const {
            for(unsigned i=0;i<GuardSlotSectorBytes;++i)output[i]=data[index*GuardSlotSectorBytes+i];
            return true;
        }
    } file{data};
    uint8_t disk[32];
    BrookUpdateHash(reinterpret_cast<const uint8_t*>(identity),96,disk); // The normal guard has checked this exact identity.
    GuardSlotJournal journal;
    const bool valid=bytes==length && GuardSlotRead(file,disk,journal);
    FreePages(bs,reinterpret_cast<EFI_PHYSICAL_ADDRESS>(data),bytes);
    if(valid)health=journal.health;
    return valid;
}

struct UpdateCandidates {
    uint8_t records[BROOK_UPDATE_ONLINE_SLOTS][128]{};
    unsigned order[BROOK_UPDATE_ONLINE_SLOTS]{};
    unsigned count=0;
    unsigned preferred=0;
    bool third=false;
};

static bool ReadUpdateRecord(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,const char16_t* path,
                             uint8_t (&record)[128],bool& absent)
{
    UINTN size=0;
    FileReadState state{};
    auto* data=ReadFile(image,bs,path,&size,128,0,&state);
    absent=state==FileReadState::Missing;
    if(!data)return false;
    if(size==sizeof(record))for(unsigned j=0;j<size;++j)record[j]=data[j];
    FreePages(bs,reinterpret_cast<EFI_PHYSICAL_ADDRESS>(data),size);
    return size==sizeof(record);
}

static bool ReadUpdateCandidates(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,UpdateCandidates& out)
{
    constexpr const char16_t* selectors[]={u"UPDATES\\SELECT0.BIN",u"UPDATES\\SELECT1.BIN",u"UPDATES\\SELECT2.BIN"};
    bool absent=false;
    for(unsigned i=0;i<2;++i)(void)ReadUpdateRecord(image,bs,selectors[i],out.records[i],absent);
    out.third=ReadUpdateRecord(image,bs,selectors[2],out.records[2],absent);
    if(!out.third && !absent){out.third=true;return false;}
    const int count=BrookUpdateOrder(out.records,out.third?3:2,out.order);
    if(count<0)return false;
    out.count=unsigned(count);
    if(!out.third) {
        for(unsigned i=0;i<out.count;++i)if(BrookUpdateGet32(out.records[out.order[i]]+16)>1)return false;
        return true;
    }
    uint8_t route[2][128];
    if(!ReadUpdateRecord(image,bs,u"UPDATES\\ROUTE0.BIN",route[0],absent) ||
       !ReadUpdateRecord(image,bs,u"UPDATES\\ROUTE1.BIN",route[1],absent))return false;
    const int newest=BrookDellRouteNewest(route[0],route[1]);
    if(newest==-2)return false;
    out.preferred=unsigned(BrookDellRoutePreference(out.records,out.order,out.count,
                                                  newest>=0?route[newest]:nullptr));
    return true;
}

UpdatePairResult LoadUpdatePair(EFI_HANDLE image,EFI_BOOT_SERVICES* bs,
                    uint8_t*& kernel,UINTN& kb,uint8_t*& initrd,UINTN& ib,
                    BootGuardSlot& selection,const char* guardIdentity) {
    selection={};kernel=nullptr;initrd=nullptr;kb=0;ib=0;
    UpdateCandidates candidates;
    const bool selectorsValid=ReadUpdateCandidates(image,bs,candidates);
    GuardSlotHealth health{};
    if(!ReadSlotHealth(image,bs,guardIdentity,health))return UpdatePairResult::RecoveryRequired;
    const auto unavailable=health.sequence||candidates.third?UpdatePairResult::RecoveryRequired:UpdatePairResult::Unavailable;
    if(!selectorsValid || !candidates.count)return unavailable;
    if(candidates.third) {
        if(!guardIdentity)return UpdatePairResult::RecoveryRequired;
        GuardSlotHealth other;
        if(!ReadSlotHealth(image,bs,guardIdentity,other,true))return UpdatePairResult::RecoveryRequired;
        health.slots[2]=other.slots[0];
    }
    const unsigned preferred=candidates.preferred;
    const bool preferredEligible=GuardSlotEligible(health,SlotKey(candidates.records[candidates.order[preferred]]));
    for(unsigned attempt=0;attempt<candidates.count;++attempt) {
        const unsigned rank=attempt==0?preferred:attempt<=preferred?attempt-1:attempt;
        const auto& record=candidates.records[candidates.order[rank]];
        const auto key=SlotKey(record);
        if(!GuardSlotEligible(health,key))continue;
        // In three-slot mode a rollback chooses the newest verified prior
        // healthy pair. Older A/B policy also allowed an untried fallback.
        if(attempt && candidates.third &&
           (!GuardSlotMatches(health,key)||health.slots[key.slot].starts))continue;
        if(!Pair(image,bs,record,kernel,kb,initrd,ib))continue;
        selection=key;
        ConsolePrint(u"Brook update generation ");
        ConsolePrintDec(selection.generation);
        ConsolePrintLine(u" verified");
        return attempt&&(candidates.third||!preferredEligible)?UpdatePairResult::Previous:UpdatePairResult::Loaded;
    }
    return unavailable;
}

bool LoadEmergencyUpdatePair(EFI_HANDLE image, EFI_BOOT_SERVICES* bs,
    uint8_t*& kernel, UINTN& kb, uint8_t*& initrd, UINTN& ib, BootGuardSlot& selection)
{
    selection = {};
    kernel = initrd = nullptr;
    kb = ib = 0;
    UpdateCandidates candidates;
    if(!ReadUpdateCandidates(image,bs,candidates))return false;
    for(unsigned attempt=0;attempt<candidates.count;++attempt) {
        const auto& record=candidates.records[candidates.order[attempt]];
        const auto key=SlotKey(record);
        if(!GuardSlotKeyValid(key) || !Pair(image,bs,record,kernel,kb,initrd,ib))continue;
        selection=key;
        return true;
    }
    return false;
}

}}
