#pragma once
#include "brook_rust.h"
#include "volume_probe.h"
#include "rust_facade/ForeignText.h"

// Pure snapshot facade. Disk reads, callback ownership and static C++ text pointers remain
// with the caller. This facade has no live kernel consumers until a separately reviewed cutover.
namespace brook::rust_facade {

inline const char* VolumeFsName(VolumeFs fs) {
    switch (brook_rust_storage_volume_fs_name(static_cast<uint8_t>(fs))) {
    case BrookRustVolumeFs_Fat12: return "fat12";
    case BrookRustVolumeFs_Fat16: return "fat16";
    case BrookRustVolumeFs_Fat32: return "fat32";
    case BrookRustVolumeFs_ExFat: return "exfat";
    case BrookRustVolumeFs_Ntfs: return "ntfs";
    case BrookRustVolumeFs_BitLocker: return "bitlocker";
    case BrookRustVolumeFs_Ext2: return "ext2";
    case BrookRustVolumeFs_Ext3: return "ext3";
    case BrookRustVolumeFs_Ext4: return "ext4";
    case BrookRustVolumeFs_Luks: return "luks";
    case BrookRustVolumeFs_Brkvol: return "brkvol";
    case BrookRustVolumeFs_Swap: return "swap";
    case BrookRustVolumeFs_Unknown: break;
    }
    return "unknown";
}
inline bool VolumeFsIsFat(VolumeFs fs) {
    return brook_rust_storage_volume_fs_is_fat(static_cast<uint8_t>(fs));
}

namespace volume_detail {
inline const char* Unsupported(BrookRustVolumeUnsupported reason) {
    switch (reason) {
    case BrookRustVolumeUnsupported_None: return nullptr;
    case BrookRustVolumeUnsupported_Brkvol: return "encrypted (BRKVOL1)";
    case BrookRustVolumeUnsupported_Luks: return "encrypted (LUKS)";
    case BrookRustVolumeUnsupported_BitLocker: return "encrypted (BitLocker)";
    case BrookRustVolumeUnsupported_ExFat: return "exFAT is not enabled in the FAT driver";
    case BrookRustVolumeUnsupported_Swap: return "swap";
    case BrookRustVolumeUnsupported_ExternalJournal: return "external journal device";
    case BrookRustVolumeUnsupported_NeedsRecovery: return "journal needs recovery (replay it on Linux first)";
    case BrookRustVolumeUnsupported_Ext4: return "ext4 features (extents/64bit/flex_bg) not supported read-only yet";
    }
    return "filesystem is read-only in Brook";
}
inline const char* WriteBlocked(BrookRustVolumeWriteBlocked reason) {
    switch (reason) {
    case BrookRustVolumeWriteBlocked_None: return nullptr;
    case BrookRustVolumeWriteBlocked_Unclean: return "not cleanly unmounted (check it on Linux)";
    case BrookRustVolumeWriteBlocked_ExtRoCompat: return "ext read-only-compatible features the writer does not maintain";
    }
    return "filesystem is read-only in Brook";
}
inline const char* WriteReason(BrookRustWriteReason reason,const char* blocked) {
    switch (reason) {
    case BrookRustWriteReason_NtfsReadOnly: return "NTFS is read-only";
    case BrookRustWriteReason_FilesystemReadOnly: return "filesystem is read-only in Brook";
    case BrookRustWriteReason_WindowsDisk: return "Windows disk (NTFS, BitLocker or Microsoft GPT type): read-only";
    case BrookRustWriteReason_Blocked: return blocked;
    case BrookRustWriteReason_OptedOut: return "read-only (/etc/brook-volumes-ro)";
    case BrookRustWriteReason_Allowlisted: return "read-write (allowlisted)";
    case BrookRustWriteReason_Multiboot: return "multi-boot stick (E2B/Ventoy): read-only unless allowlisted";
    case BrookRustWriteReason_Ext3: return "ext3: read-only unless allowlisted (journal not maintained)";
    case BrookRustWriteReason_RemovableDefault: return "read-write (removable default)";
    }
    return "filesystem is read-only in Brook";
}
inline bool Publish(const BrookRustVolumeTextOutcome& result,char* out,unsigned capacity) {
    if (!out || result.written>capacity || result.written>sizeof(result.bytes)) return false;
    for (unsigned i=0;i<result.written;++i) out[i]=char(result.bytes[i]);
    return result.succeeded;
}
} // namespace volume_detail

inline VolumeIdentity VolumeProbe(const uint8_t* head,uint32_t bytes) {
    const auto result=brook_rust_storage_volume_probe({head,bytes});
    VolumeIdentity id{};
    static_assert(sizeof(id.label)==sizeof(result.label));
    static_assert(sizeof(id.uuid)==sizeof(result.uuid));
    id.fs=static_cast<VolumeFs>(result.fs);
    for (unsigned i=0;i<sizeof(id.label);++i) id.label[i]=char(result.label[i]);
    for (unsigned i=0;i<sizeof(id.uuid);++i) id.uuid[i]=char(result.uuid[i]);
    id.unsupported=volume_detail::Unsupported(result.unsupported);
    id.fatRootSector=result.fat_root_sector;
    id.fatRootBytes=result.fat_root_bytes;
    id.brookBoot=result.brook_boot;
    id.multiboot=result.multiboot;
    id.writeBlocked=volume_detail::WriteBlocked(result.write_blocked);
    return id;
}
inline bool VolumeFatRootHas(const uint8_t* dir,uint32_t bytes,const char* name83) {
    if (!name83) return false;
    BrookRustVolumeFatShortName name{};
    for (unsigned i=0;i<sizeof(name.bytes);++i) name.bytes[i]=uint8_t(name83[i]);
    return brook_rust_storage_volume_fat_root_has({dir,bytes},name);
}
inline bool VolumeFatRootIsBrookBoot(const uint8_t* dir,uint32_t bytes) {
    return brook_rust_storage_volume_root_markers({dir,bytes}).brook_boot;
}
inline bool VolumeFatRootIsMultiboot(const uint8_t* dir,uint32_t bytes) {
    return brook_rust_storage_volume_root_markers({dir,bytes}).multiboot;
}
inline bool VolumeLabelIsMultiboot(const char* label) {
    constexpr unsigned MaximumMarkerBytes=9;
    return brook_rust_storage_volume_label_is_multiboot(LendNulTerminatedText(label,MaximumMarkerBytes));
}
inline bool VolumeGptHasMicrosoftType(const uint8_t* header,const uint8_t* entries,uint32_t bytes) {
    constexpr size_t HeaderPrefixBytes=88;
    if (!header || !entries) return false;
    return brook_rust_storage_volume_gpt_has_microsoft_type({header,HeaderPrefixBytes},{entries,bytes});
}
inline bool VolumeFatRootLabel(const uint8_t* dir,uint32_t bytes,char* out,unsigned capacity) {
    if (!out || !capacity) return false;
    return volume_detail::Publish(brook_rust_storage_volume_fat_root_label({dir,bytes},capacity),out,capacity);
}
inline void VolumeMediaName(const char* label,const char* fallback,char* out,unsigned capacity) {
    if (!out || capacity<2) return;
    constexpr unsigned MaximumMediaNameBytes=40;
    const unsigned limit=capacity-1<MaximumMediaNameBytes?capacity-1:MaximumMediaNameBytes;
    // The original skips all leading spaces before its bounded output copy.
    const auto lend=[limit](const char* source) {
        if (source) while (*source==' ') ++source;
        return LendNulTerminatedTextTruncated(source,limit);
    };
    volume_detail::Publish(brook_rust_storage_volume_media_name(lend(label),lend(fallback),capacity),out,capacity);
}
template<typename Taken>
inline bool VolumeUniqueName(char* name,unsigned capacity,Taken taken) {
    if (!name || !capacity) return false;
    if (!taken(name)) return true;
    unsigned base=0;
    while (base<capacity && name[base]) ++base;
    if (base==capacity) return false;
    for (unsigned n=BrookRustUniqueFirstSuffix;n<BrookRustUniqueSuffixLimit;++n) {
        const auto suffix=brook_rust_storage_volume_unique_suffix(base,capacity,n);
        if (!suffix.succeeded || suffix.length>sizeof(suffix.bytes) || suffix.at>=capacity
            || suffix.length>=capacity-suffix.at) return false;
        for (unsigned i=0;i<suffix.length;++i) name[suffix.at+i]=char(suffix.bytes[i]);
        name[suffix.at+suffix.length]=0;
        if (!taken(name)) return true;
    }
    return false;
}
inline bool VolumeAllowlisted(const char* list,uint32_t bytes,const char* uuid) {
    return brook_rust_storage_volume_list_policy({reinterpret_cast<const uint8_t*>(list),bytes},LendNulTerminatedText(uuid,bytes)).allowlisted;
}
inline bool VolumeOptedOut(const char* list,uint32_t bytes,const char* uuid) {
    return brook_rust_storage_volume_list_policy({reinterpret_cast<const uint8_t*>(list),bytes},LendNulTerminatedText(uuid,bytes)).opted_out;
}
inline VolumeWriteDecision VolumeDecideWrite(const VolumeWriteInput& in) {
    const auto decision=brook_rust_storage_volume_decide_write({
        static_cast<uint8_t>(in.fs),uint8_t(in.unsupported!=nullptr),uint8_t(in.writeBlocked!=nullptr),
        uint8_t(in.allowlisted),uint8_t(in.optedOut),uint8_t(in.windowsDisk),uint8_t(in.multibootDisk)
    });
    return {decision.read_write,volume_detail::WriteReason(decision.reason,in.writeBlocked)};
}
inline VolumeSealPlan VolumePlanDiskSeal(uint64_t diskBytes,const VolumeExtent* writable,unsigned count) {
    static_assert(sizeof(VolumeExtent)==2*sizeof(uint64_t));
    static_assert(offsetof(VolumeExtent,start)==0 && offsetof(VolumeExtent,length)==sizeof(uint64_t));
    VolumeSealPlan plan{};
    static_assert(sizeof(plan.ranges)==BrookRustVolumeSealOutputBytes);
    const auto result=brook_rust_storage_volume_plan_disk_seal(
        diskBytes,{reinterpret_cast<const uint8_t*>(writable),size_t(count)*sizeof(VolumeExtent)},
        {reinterpret_cast<uint8_t*>(plan.ranges),sizeof(plan.ranges)});
    if (!result.valid || result.count>VolumeSealPlan::MaxRanges) return {};
    plan.valid=true;
    plan.count=result.count;
    return plan;
}
} // namespace brook::rust_facade
