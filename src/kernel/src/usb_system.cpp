#include "usb_system.h"
#include "boot_logo.h"
#include "usb_system_layout.h"
#if defined(BROOK_VOLUME_ENCRYPTION)
#include "cryptvol.h"
#include "usb_encrypted_backing.h"
#endif
#include "usb_disk_seal_map.h"
#include "volumes.h"
#include "fs/ntfs_vfs.h"
#include "apic.h"
#include "audio.h"

#include "block_write_leases.h"
#include "boot_features.h"
#include "boot_stick.h"
#include "boot_volume_scan.h"
#include "../../shared/brook_boot_stick.h"
#include "device.h"
#include "ext2_vfs.h"
#include "ext2_trim_plan.h"
#include "usb_trim_batch.h"
#include "gpt.h"
#include "memory/heap.h"
#include "sync/kmutex.h"
#include "mount_namespace.h"
#include "kprintf.h"
#include "large_data_session.h"
#include "exec_image.h"
#include "lastlog.h"
#include "process.h"
#include "scheduler.h"
#include "shell.h"
#include "shutdown.h"
#include "usb_system_fsck.h"
#include "usb_system_fsck_policy.h"
#include "vfs_path.h"
#include "../../shared/update/payload.h"
#include "serial.h"
#include "strong_random.h"
#include "string.h"
#include "vfs.h"
#include "writable_desktop.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "usb_system_pairing.h"
#endif

namespace brook {
struct BootVolumeKeyIdentity;
namespace {
UsbSystemStatus boot;
UsbSystemRecord record;
LargeDataSession session;
Device* disk;
#if defined(BROOK_VOLUME_ENCRYPTION)
UsbEncryptedBacking encryptedBacking;
#endif
#if defined(BROOK_RTX_PAIRING_RUNTIME)
UsbSystemPairingBacking pairingBacking;
#endif
DeviceWriteWindow bootWindow{}, systemWindow{};
bool ready, open, uncertain, clean, finalAttempted, ext2StreamIo;
constexpr char kUsbUasFeature[] = "usb-uas";
bool uasImage = false, uasDriverReported = false;
UsbSystemTransportPolicy transportPolicy{};
int finalError;
uint64_t reads, writes, flushes, errors;

bool ReadExact(Device* device,uint64_t at,void* data,uint32_t bytes) {
    return device->ops->read(device,at,data,bytes)==int(bytes);
}

void ShowHex(char (&out)[33],const uint8_t (&id)[16]) {
    constexpr char hex[]="0123456789abcdef";
    for(unsigned i=0;i<16;++i){out[2*i]=hex[id[i]>>4];out[2*i+1]=hex[id[i]&15];}
}

int SetWindow(bool enable) {
    DeviceWriteWindow window=enable?systemWindow:DeviceWriteWindow{};
    const int error=disk->ops->ioctl(disk,DEVICE_IOCTL_USB_SYSTEM_WINDOW,&window);
    if(!error)__atomic_store_n(&open,enable,__ATOMIC_RELEASE);
    return error;
}

bool IsUncertain() {
    return __atomic_load_n(&uncertain,__ATOMIC_ACQUIRE) ||
        (disk && disk->ops->ioctl(disk,DEVICE_IOCTL_WRITE_FENCED,nullptr)>0);
}

int IoError(int error) {
    __atomic_add_fetch(&errors,1,__ATOMIC_RELAXED);
    if(!__atomic_exchange_n(&uncertain,true,__ATOMIC_ACQ_REL)) {
        SetWindow(false);
        KPrintf("usb-system: I/O failed (%d); write window closed, filesystem uncertain\n",error);
    }
    return error<0?error:-5;
}

bool RangeValid(uint64_t offset,uint64_t size) {
    return disk && offset<=systemWindow.length && size<=systemWindow.length-offset && size<=0x7fffffffu;
}
UsbReadHistogram sources[UsbReadSourceCount]{};
uint64_t admissionUs,transportUs,transportIdentityUs,sessionUs,mountUs;

void RecordRead(UsbReadSource source,uint64_t bytes) {
    const unsigned index=unsigned(source);
    if(index>=UsbReadSourceCount)return;
    const unsigned bucket=bytes<=512?0:bytes<=4096?1:bytes<=16384?2:bytes<=65536?3:4;
    __atomic_fetch_add(&sources[index].requests[bucket],1,__ATOMIC_RELAXED);
    __atomic_fetch_add(&sources[index].bytes,bytes,__ATOMIC_RELAXED);
}

int ReadTagged(uint64_t offset,void* data,uint64_t size,UsbReadSource source) {
    if(!RangeValid(offset,size))return -22;
    __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED);
    RecordRead(source,size);
    const int result=disk->ops->read(disk,systemWindow.start+offset,data,size);
    return result==int(size)?result:IoError(result);
}
int Read(Device*,uint64_t offset,void* data,uint64_t size) {
    return ReadTagged(offset,data,size,ready?UsbReadSource::Other:UsbReadSource::Boot);
}
int Write(Device* owner,uint64_t offset,const void* data,uint64_t size) {
    if(!RangeValid(offset,size))return -22;
    if(!size)return 0;
    if(IsUncertain() || !__atomic_load_n(&open,__ATOMIC_ACQUIRE))return -30;
    __atomic_add_fetch(&writes,1,__ATOMIC_RELAXED);
    const int result=DeviceWriteLeased(disk,owner,systemWindow.start+offset,data,size);
    return result==int(size)?result:IoError(result);
}
int Control(Device*,uint32_t request,void* argument) {
    if(request==DEVICE_IOCTL_READ_ONLY)return 0;
    if(request==DEVICE_IOCTL_EXT2_STREAM_IO)return ext2StreamIo?1:0;
    if(request==DEVICE_IOCTL_PREFERRED_READ_BYTES)
        return disk->ops->ioctl(disk,request,nullptr);
    if(request==DEVICE_IOCTL_USB_TAGGED_READ) {
        if(!argument)return 1;
        const auto& read=*static_cast<const UsbTaggedRead*>(argument);
        return ReadTagged(read.offset,read.data,read.bytes,read.source);
    }
    if(request==DEVICE_IOCTL_USB_READ_DMA) {
        if(!argument)return -22;
        auto& relative=*static_cast<UsbDmaRead*>(argument);
        if(!RangeValid(relative.offset,relative.bytes))return -22;
        if(IsUncertain())return -95;
        UsbDmaRead absolute{systemWindow.start+relative.offset,relative.physical,relative.bytes,false};
        const int result=disk->ops->ioctl(disk,request,&absolute);
        relative.retain=absolute.retain;
        if(result==-95)return result;
        if(result==int(relative.bytes) && relative.physical>=(16ull<<30)){
            static bool reportedHighDma=false;
            if(!__atomic_exchange_n(&reportedHighDma,true,__ATOMIC_RELAXED))
                SerialPrintf("USB_SYSTEM_HIGH_DMA phys=%lx bytes=%u\n",relative.physical,relative.bytes);
        }
        __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED);
        RecordRead(relative.source,relative.bytes);
        return result==int(relative.bytes)?result:IoError(result);
    }
    if(request==DEVICE_IOCTL_WRITE_FENCED)return IsUncertain()?1:0;
    if(request!=DEVICE_IOCTL_FLUSH)return -95;
    if(IsUncertain() || !__atomic_load_n(&open,__ATOMIC_ACQUIRE))return -5;
    __atomic_add_fetch(&flushes,1,__ATOMIC_RELAXED);
    const int result=DeviceFlush(disk);
    return result?IoError(result):0;
}
uint64_t Blocks(Device*) {return systemWindow.length/512;}
uint32_t BlockSize(Device*) {return 512;}
const BlockDeviceOps ops{Read,Write,Control,nullptr,Blocks,BlockSize};
Device dataDevice{reinterpret_cast<const DeviceOps*>(&ops),"usb-system",DeviceType::Block,nullptr};

WritableDesktopIo SessionIo() {
    return {&dataDevice,
        [](void* p,uint64_t at,void* data,uint32_t n){return Read(static_cast<Device*>(p),at,data,n);},
        [](void* p,uint64_t at,const void* data,uint32_t n){return DeviceWrite(static_cast<Device*>(p),at,data,n);},
        [](void* p){return DeviceFlush(static_cast<Device*>(p));}};
}

int MaybeTrim(uint8_t* gdt,uint32_t gdtCapacity) {
    auto* marker=VfsOpen("/etc/usb-system-trim",VFS_O_STREAM);
    if(!marker)return 0;
    VnodeStat stat{};
    char mode[32]{};
    uint64_t offset=0;
    const bool valid=!VfsStat(marker,&stat) && !stat.isDir && !stat.isSymlink &&
        stat.size<=sizeof(mode) && VfsRead(marker,mode,stat.size,&offset)==int(stat.size);
    VfsRelease(marker);
    SsdTrimRequest request{};
    if(!valid || !SsdTrimParseRequest(mode,uint32_t(stat.size),request) ||
       (request.run && !request.maximumMiB)) {
        KPrintf("USB_SYSTEM_TRIM {\"state\":\"invalid-marker\"}\n");
        return 0;
    }
    UsbUnmapLimits limits{};
    int result=disk->ops->ioctl(disk,DEVICE_IOCTL_USB_UNMAP_LIMITS,&limits);
    if(result) {
        KPrintf("USB_SYSTEM_TRIM {\"state\":\"probe\",\"error\":%d}\n",result);
        return result==-95?0:IoError(result);
    }
    UsbTrimBatchPlan plan(limits,uint64_t(request.maximumMiB)*2048);
    if(!plan.maxSectors || !plan.maxRanges)return 0;
    auto* scan=static_cast<Ext2TrimScan*>(kmalloc(sizeof(Ext2TrimScan)));
    if(!scan)return -12;
    const TrimRange bounds{systemWindow.start/512,systemWindow.length/512};
    uint32_t batches=0;
    auto submit=[&](const DeviceWriteWindow* ranges,uint32_t count) {
        if(request.run) {
            // The first scan pass has validated the whole bitmap and GDT.
            // Publish the dirty marker before issuing the first discard.
            if(!session.dirty)
                result=session.Begin(SessionIo(),systemWindow.length,record.uuid,gdt,gdtCapacity);
            UsbUnmapBatch batch{ranges,count};
            if(!result)result=DeviceUsbUnmapLeased(disk,&dataDevice,batch);
            if(result)return false;
        }
        for(uint32_t i=0;i<count;++i)
            KPrintf("USB_SYSTEM_TRIM_RANGE {\"mode\":\"%s\",\"lba\":%lu,\"sectors\":%lu}\n",
                request.run?"run":"dry-run",ranges[i].start/512,ranges[i].length/512);
        ++batches;
        return true;
    };
    const auto scanned=Ext2TrimScanClean(bounds,record.uuid,request.minimumMiB*256,*scan,
        [&](uint64_t at,void* data,uint32_t size) {
            return Read(&dataDevice,at,data,size)==int(size);
        },[&](TrimRange range) {
            return plan.Add(range,submit);
        });
    kfree(scan);
    if(scanned==Ext2TrimScanResult::Ok) {
        if(plan.Drain(submit) && request.run && batches)result=DeviceFlush(&dataDevice);
    } else if(scanned!=Ext2TrimScanResult::Cancelled) {
        result=scanned==Ext2TrimScanResult::IoError?-5:-117;
    }
    KPrintf("USB_SYSTEM_TRIM {\"state\":\"done\",\"mode\":\"%s\",\"batches\":%u,\"sectors\":%lu,\"error\":%d}\n",
        request.run?"run":"dry-run",batches,plan.total,result);
    return !request.run && scanned==Ext2TrimScanResult::Invalid?0:result;
}

BootVolumeResult bootSelection=BootVolumeResult::Match;

void PrintStopReason() {
    BootStickExplainRefusal(bootSelection);
    // These say themselves what to do; checking the system SSD would not help.
    const bool explained=bootSelection==BootVolumeResult::Ambiguous || bootSelection==BootVolumeResult::Unanswered ||
                         bootSelection==BootVolumeResult::TooSlow;
    KPrintf("usb-system: %s (%d). Desktop stopped.%s\n",boot.stage,boot.error,
            explained?"":" Check the system SSD from the host.");
}

bool Fail(const char* stage,int error) {
    if(__atomic_load_n(&open,__ATOMIC_ACQUIRE))SetWindow(false);
    boot.stage=stage;boot.error=error;boot.dirty=boot.dirty || session.dirtyAttempted;
    SerialPrintf("USB_SYSTEM_MAINTENANCE stage=%s error=%d\n",stage,error);
    PrintStopReason();
    return false;
}

const char* BootVolumeStage(BootVolumeResult result) {
    switch(result) {
    case BootVolumeResult::Ambiguous:return "boot-volume-ambiguous";
    case BootVolumeResult::Unanswered:return "boot-volume-scan";
    case BootVolumeResult::TooSlow:return "boot-volume-slow";
    case BootVolumeResult::Damaged:return "gpt-identity";
    default:return "boot-volume";
    }
}

bool ValidateGpt(Device* parent,const uint8_t* bootGuid,uint32_t bootEntry,uint64_t first,uint64_t count,
                 BootVolumeKeyIdentity* encrypted=nullptr) {
    if(!parent || DeviceBlockSize(parent)!=512)return false;
    const uint64_t sectors=DeviceBlockCount(parent);
    if(sectors<68 || sectors>uint64_t(0xffffffffu)+1)return false;
    uint8_t sector[512];
    StrictGptHeader primary{},backup{};
    if(!ReadExact(parent,0,sector,sizeof(sector)) ||
       StrictGptProtectiveMbr(sector,sectors)!=StrictMbrResult::Protective ||
       !ReadExact(parent,512,sector,sizeof(sector)) ||
       StrictGptCheckHeader(sector,512,sectors,false,primary)!=StrictGptResult::Ok ||
       !ReadExact(parent,(sectors-1)*512,sector,sizeof(sector)) ||
       StrictGptCheckHeader(sector,512,sectors,true,backup)!=StrictGptResult::Ok ||
       primary.count!=backup.count || primary.entrySize!=backup.entrySize)return false;
    const uint32_t bytes=primary.count*primary.entrySize;
    auto* entries=static_cast<uint8_t*>(kmalloc(2*bytes));
    if(!entries)return false;
    const bool ok=ReadExact(parent,primary.entriesLba*512,entries,bytes) &&
        ReadExact(parent,backup.entriesLba*512,entries+bytes,bytes) &&
        StrictGptCheckCopies(primary,entries,backup,entries+bytes,bytes)==StrictGptResult::Ok &&
        UsbSystemEntriesMatch(primary,entries,bootEntry,bootGuid,first,count,record);
#if defined(BROOK_VOLUME_ENCRYPTION)
    if (ok && encrypted) *encrypted = UsbEncryptedPartition(primary, entries, KernelBootVolumeKey());
#endif
    kfree(entries);
    return ok;
}
}

bool UsbSystemRequested() {return boot.configured;}
void UsbSystemStatusLine() {if(boot.configured && boot.error)PrintStopReason();}
bool UsbSystemUasImageDefault(bool& enabled) {
    if (!__atomic_load_n(&uasDriverReported, __ATOMIC_ACQUIRE)) return false;
    enabled = uasImage;
    return true;
}

void UsbSystemConfigure() {
    VnodeStat stat{};
    const int lookup=VfsLstatPath("/etc/usb-system",&stat);
    if(lookup==-2)return;
    boot.configured=true;
    boot.stage="record";
    if(lookup || stat.isDir || stat.isSymlink)return;
    auto* node=VfsOpen("/etc/usb-system",VFS_O_STREAM);
    if(!node)return;
    char data[128];
    uint64_t offset=0;
    const int length=VfsRead(node,data,sizeof(data),&offset);
    VfsClose(node);
    boot.parsed=length>0 && length<int(sizeof(data)) && UsbSystemParse(data,length,record);
    if(!boot.parsed)return;
    if (auto* marker = VfsOpen("/etc/usb-uas")) {
        VfsRelease(marker);
        uasImage = true;
    }
    const auto override = BootFeatureOverride("ext2-stream-io");
    if (override.data) {
        ext2StreamIo = features::Matches(override, "on");
        KPrintf("features: ext2-stream-io=%s\n", ext2StreamIo ? "on" : "off");
    } else {
        VnodeStat tuning{};
        ext2StreamIo = !VfsLstatPath("/etc/ext2-stream-io", &tuning) &&
            !tuning.isDir && !tuning.isSymlink;
    }
    boot.firstLba=record.first;
    boot.sectors=record.sectors;
    ShowHex(boot.partitionGuid,record.guid);
    ShowHex(boot.fsUuid,record.uuid);
}

static uint64_t MountClockNs() {
    const auto precise = AudioClockNowNs();
    return precise ? precise : ApicTickCount() * 1000000;
}

static int PrepareProfileBoot(const VfsPath& root) {
    constexpr const char* directory = "/data/.brook-transfer";
    int openError = 0;
    auto* listing = VfsOpenAt(root, root, directory, VFS_O_READ, 0, 0, &openError);
    if (!listing) {
        KPrintf("usb-system: cannot list profile transfers (%d)\n", openError);
        return openError ? openError : -5;
    }
    uint32_t cookie = 0;
    DirEntry entry{};
    int count;
    int error = 0;
    while ((count = VfsReaddir(listing, &entry, &cookie)) > 0) {
        if (entry.isDir || strlen(entry.name) != 37 || strcmp(entry.name + 32, ".part")) continue;
        bool transfer = true;
        for (unsigned i = 0; i < 32; ++i) {
            const char c = entry.name[i];
            transfer &= (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }
        if (!transfer) continue;
        char path[80] = "/data/.brook-transfer/";
        memcpy(path + strlen(path), entry.name, 38);
        error = VfsRemoveAt(root, root, path, false);
        if (error) break;
        cookie = 0;
    }
    VfsClose(listing);
    if (error || count < 0) return error ? error : count;
    uint8_t random[16];
    if (!StrongRandomBytes(random, sizeof(random))) {
        KPrintf("usb-system: profile boot entropy unavailable\n");
        return -5;
    }
    char text[33];
    ShowHex(text, random);
    auto* writer = VfsOpenAt(root, root, "/data/.brook-profile-boot",
                             VFS_O_CREATE | VFS_O_EXCL | VFS_O_WRITE, 0644, 0, &openError);
    if (!writer) {
        KPrintf("usb-system: cannot create profile boot identity (%d)\n", openError);
        return openError ? openError : -5;
    }
    uint64_t offset = 0;
    const int written = VfsWrite(writer, text, 32, &offset);
    VfsClose(writer);
    return written == 32 ? 0 : -5;
}

// The authenticated bulk helper and profile-stage capacity probe share this
// path. Bind it to the admitted system filesystem before userspace starts.
static int BindProfileTransfer() {
    VnodeStat marker{};
    const int markerResult = VfsLstatPath("/etc/usb-profile-plan.pub", &marker);
    if (markerResult == -2) return 0;
    if (markerResult) return markerResult;
    if (marker.isDir || marker.isSymlink) return -22;
    constexpr char source[] = "/nix/var/.brook-transfer";
    constexpr char target[] = "/data/.brook-transfer";
    VfsPath root{}, nix{}, var{}, transfer{};
    int error = VfsPathRoot(&root);
    if (!error) error = VfsPathResolve(root, root, "/nix", &nix, false);
    if (!error) error = VfsPathResolve(root, root, "/nix/var", &var, false);
    if (!error && (nix.attachment == root.attachment || nix.attachment != var.attachment)) error = -18;
    // WritableDesktopPrepareDirect already admitted /data as a tmpfs mount.
    const char* directories[] = {"/nix/var", "/data"};
    for (const char* path : directories) {
        VnodeStat stat{};
        if (!error) error = VfsStatAt(root, root, path, &stat, false);
        if (!error && (!stat.isDir || stat.isSymlink)) error = -20;
        if (error) {
            KPrintf("usb-system: profile transfer parent %s (%d)\n", path, error);
            break;
        }
    }
    const char* paths[] = {source, target};
    for (const char* path : paths) {
        if (error) break;
        const int created = VfsMkdirAt(root, root, path, 0755, 0);
        if (created && created != -17) {
            error = created;
            break;
        }
        VnodeStat stat{};
        error = VfsStatAt(root, root, path, &stat, false);
        if (!error && (!stat.isDir || stat.isSymlink || stat.uid != 0 || (stat.mode & 0022))) error = -13;
        if (error) KPrintf("usb-system: profile transfer directory %s (%d)\n", path, error);
    }
    if (!error) error = VfsPathResolve(root, root, source, &transfer, false);
    if (!error && nix.attachment != transfer.attachment) error = -18;
    if (!error)
        error = VfsMountNamespaceBindAt(VfsMountNamespaceInitial(), root, root, source, target);
    VfsPathRelease(transfer);
    VfsPathRelease(var);
    VfsPathRelease(nix);
    if (!error) error = PrepareProfileBoot(root);
    VfsPathRelease(root);
    boot.profileTransferReady = !error;
    return error;
}

namespace {
// Boot-time repair state (usb_system_fsck.h). The checker image is loaded and
// verified before the scheduler starts and released once the child exists.
ExecutableImage checker{};
LargeExt2Geometry admitted{};
uint8_t reservedDrive;
bool fsckPending;
int fsckExit=-1;

void ReleaseChecker() {if(checker.data)FreeExecutableImage(&checker);checker={};}

bool Refuse(const char* reason,int detail) {
    ReleaseChecker();
    if(!strcmp(boot.fsck,"running"))boot.fsck="refused";
    KPrintf("usb-system: BROOK_SYSTEM was not repaired: %s (%d). Run e2fsck -f on BROOK_SYSTEM from Linux.\n",
            reason,detail);
    return Fail("needs-filesystem-check",-117);
}

// The checker must be the pinned static e2fsck. Anything else keeps the
// pre-repair refusal, so a missing or replaced binary is never executed.
bool PrepareChecker() {
    VnodeStat marker{};
    if(VfsLstatPath(UsbSystemFsckOptOut,&marker)!=-2) {
        boot.fsck="disabled";
        KPrintf("usb-system: automatic repair disabled by %s\n",UsbSystemFsckOptOut);
        return false;
    }
    const char* problem = nullptr;
    const int error = ReadPinnedBootFsck(&checker, &problem);
    if(error) {
        ReleaseChecker();
        boot.fsck="unavailable";
        KPrintf("usb-system: automatic repair unavailable: %s %s (%d)\n",UsbSystemFsckPath,problem,error);
        return false;
    }
    return true;
}

LargeExt2HeaderState ReadState() {
    uint8_t sb[1024];
    LargeExt2Geometry geometry{};
    if(!ReadExact(disk,systemWindow.start+1024,sb,sizeof(sb)))return LargeExt2HeaderState::Invalid;
    const auto state=LargeExt2ClassifyHeader(sb,sizeof(sb),systemWindow.length,record.uuid,geometry);
    if(state!=LargeExt2HeaderState::Invalid && geometry.groups!=admitted.groups)return LargeExt2HeaderState::Invalid;
    return state;
}

// Shared by the direct boot path and the post-repair path. The adapter is
// registered and leased; the extent's header has just been classified Clean.
bool Activate(uint8_t drive) {
    auto phase=MountClockNs();
    constexpr uint32_t gdtCapacity=4096*32;
    auto* gdt=static_cast<uint8_t*>(kmalloc(gdtCapacity));
    if(!gdt)return Fail("descriptor-buffer",-12);
    int error=__atomic_load_n(&open,__ATOMIC_ACQUIRE)?0:SetWindow(true);
    if(!error)error=DeviceFlush(&dataDevice);
    if(!error)error=MaybeTrim(gdt,gdtCapacity);
    if(!error && !session.dirty)
        error=session.Begin(SessionIo(),systemWindow.length,record.uuid,gdt,gdtCapacity);
    kfree(gdt);
    if(error)return Fail(error==-117?"needs-filesystem-check":"session-begin",error);
    sessionUs=(MountClockNs()-phase)/1000;phase=MountClockNs();
    if(!Ext2BindDevice(drive,&dataDevice))return Fail("ext2-bind",-16);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    uint64_t mountPublication=0;
    const bool mounted=VfsMountConfiguredWithPublication("/nix","ext2",drive,6,&mountPublication);
#else
    const bool mounted=VfsMountConfigured("/nix","ext2",drive,6);
#endif
    if(!mounted) {
        VfsDrainMountCleanup();
        return Fail("mount",-5);
    }
    WritableDesktopFailure details{};
    if(WritableDesktopPublishDirect(&details)!=WritableDesktopPublish::Ready) {
        VfsUnmount("/nix");
        return Fail(details.check,details.status);
    }
    if (const int transferError = BindProfileTransfer())
        KPrintf("usb-system: profile transfer unavailable (bind error %d)\n", transferError);
    if(!session.Arm())__builtin_trap();
    mountUs=(MountClockNs()-phase)/1000;
    ready=true;
    boot.mounted=true;boot.dirty=true;boot.stage="ready";
    WritableDesktopMarkDirectReady(drive,systemWindow.length);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    // This activation is shared by clean normal boot and successful repair.
    // The checked adapter and home bind are both published at this point.
    pairingBacking.PublishChecked(disk,mountPublication);
#endif
    BootFeatureApplied("ext2-stream-io");
    if (transportPolicy.observed != UsbSystemTransport::Unknown) {
        __atomic_store_n(&uasDriverReported, true, __ATOMIC_RELEASE);
        if (transportPolicy.observed == (transportPolicy.allowUas ? UsbSystemTransport::Uas : UsbSystemTransport::Bot))
            BootFeatureApplied(kUsbUasFeature);
    }
    SerialPrintf("USB_SYSTEM_READY disk=%d lba=%lu sectors=%lu groups=%u\n",
        boot.disk,record.first,record.sectors,admitted.groups);
    return true;
}

// The transcript was already in the boot log as the checker wrote it. Keep a
// copy beside lastlog and repeat it so the first lastlog record carries it.
void PublishTranscript() {
    uint32_t length=0;bool truncated=false;
    const char* text=UsbSystemFsckTranscriptText(&length,&truncated);
    KPrintf("usb-system: e2fsck exit=%d repaired BROOK_SYSTEM; transcript%s:\n",fsckExit,
            truncated?" (truncated)":"");
    for(uint32_t at=0;at<length;) {
        char line[200];uint32_t n=0;
        while(at<length && text[at]!='\n' && n<sizeof(line)-1)line[n++]=text[at++];
        if(at<length && text[at]=='\n')++at;
        line[n]=0;
        KPrintf("usb-system: e2fsck| %s\n",line);
    }
    VfsPath root{};
    int error=VfsPathRoot(&root);
    const char* directories[]={"/nix/var","/nix/var/log","/nix/var/log/brook"};
    for(const char* directory:directories) {
        if(error)break;
        const int made=VfsMkdirAt(root,root,directory,0755,0);
        if(made && made!=-17)error=made;
    }
    Vnode* file=nullptr;
    if(!error)file=VfsOpenAt(root,root,"/nix/var/log/brook/usb-system-fsck.log",
                             VFS_O_WRITE|VFS_O_CREATE|VFS_O_TRUNC,0644,0,&error);
    if(file) {
        char header[96]="brook usb-system: e2fsck -p -f exit=";
        int bytes=int(strlen(header));
        const int code=fsckExit<0?0:fsckExit;
        if(code>=100)header[bytes++]=char('0'+code/100);
        if(code>=10)header[bytes++]=char('0'+code/10%10);
        header[bytes++]=char('0'+code%10);
        const char* tail=truncated?" transcript truncated\n":"\n";
        memcpy(header+bytes,tail,strlen(tail)+1);bytes+=int(strlen(tail));
        uint64_t offset=0;
        int written=VfsWrite(file,header,uint32_t(bytes),&offset);
        if(written==bytes && length)written=VfsWrite(file,text,length,&offset)==int(length)?0:-5;
        else if(written==bytes)written=0;
        error=written<0?written:written?-5:0;
        if(!error)error=VfsFsync(file);
        VfsClose(file);
    } else if(!error) error=-5;
    VfsPathRelease(root);
    if(error)KPrintf("usb-system: cannot keep the e2fsck transcript (%d)\n",error);
    else KPrintf("usb-system: e2fsck transcript kept in /nix/var/log/brook/usb-system-fsck.log\n");
    LastLogRequestFlush();
}

// Runs e2fsck -p -f as root on /dev/brook-usb-system, the leased adapter of
// exactly the validated extent, then mounts, reboots or refuses.
// The splash names the check while it runs (~5 minutes for the RTX's 477 GB
// store over USB, 19 Dec); after an unclean shutdown it is a recovery.
struct SplashActivity {
    int id;
    SplashActivity(const char* text,bool recovery):id(BootLogoActivityBegin(text,recovery)){}
    ~SplashActivity(){BootLogoActivityEnd(id);}
};

bool Repair() {
    SplashActivity splash("Checking system disk",boot.dirty);
    KPrintf("usb-system: running %s -p -f on BROOK_SYSTEM (lba %lu, %lu sectors)\n",
            UsbSystemFsckPath,record.first,record.sectors);
    boot.fsck="running";
    if(const int error=SetWindow(true))return Refuse("write window",error);
    const char* argv[]={UsbSystemFsckPath,"-p","-f",UsbSystemFsckDevice,nullptr};
    const char* env[]={"PATH=/boot","LANG=C",nullptr};
    FdEntry fds[3]{};fds[0].type=FdType::DevNull;fds[1].type=fds[2].type=FdType::DebugConsole;
    Process* child=ProcessCreateExecutable(checker,4,argv,2,env,fds,0,0);
    ReleaseChecker();
    if(!child)return Refuse("cannot start e2fsck",-12);
    child->parentPid=ProcessCurrent()->tgid;
    FdReleaseOwnedEntry(child->fds[3]);child->fds[3]={};
    const uint16_t pid=child->pid;const uint64_t incarnation=child->incarnation;
    if(!UsbSystemFsckSessionBegin(&dataDevice,child)) {
        ProcessDiscardUnpublished(child);
        return Refuse("device session",-13);
    }
    SchedulerAddProcess(child);child=nullptr;
    // A large store over USB can take minutes. A hung checker must not hold
    // the boot forever; the refusal keeps the extent for a host check.
    constexpr unsigned limitMs=15*60*1000,pollMs=100;
    ChildWaitSnapshot result{};int waited=0;
    for(unsigned elapsed=0;elapsed<limitMs && !waited;elapsed+=pollMs) {
        waited=SchedulerWaitChild(ProcessCurrent(),1,pid,4,&result);
        if(!waited)SchedulerSleepMs(pollMs);
    }
    if(waited==1 && result.incarnation!=incarnation)waited=-3;
    if(waited!=1) {
        const int failure=waited;
        if(auto* process=SchedulerFindProcessReference(pid)) {
            if(process->incarnation==incarnation)SchedulerRequestFatalSignal(process,9);
            ProcessUnref(process);
        }
        for(unsigned i=0;i<3000 && waited==0;++i) {
            SchedulerSleepMs(10);waited=SchedulerWaitChild(ProcessCurrent(),1,pid,4,&result);
        }
        UsbSystemFsckSessionEnd();
        return Refuse(failure?"e2fsck wait failed":"e2fsck timed out",failure);
    }
    // The child has been reaped, so its descriptors are closed.
    if(!UsbSystemFsckSessionEnd())return Refuse("device view still open",-16);
    const bool exited=result.code==1;
    fsckExit=exited?(result.status>>8)&0xff:-1;
    const auto action=UsbSystemFsckClassify(exited,fsckExit);
    KPrintf("USB_SYSTEM_FSCK exit=%d signal=%d action=%s\n",fsckExit,exited?0:result.status&0x7f,
            action==UsbSystemFsckAction::Continue?"mount":action==UsbSystemFsckAction::Reboot?"reboot":"refuse");
    if(action==UsbSystemFsckAction::Refuse) {
        boot.fsck="refused";
        return Refuse(exited?"e2fsck left errors uncorrected":"e2fsck did not exit normally",
                      exited?fsckExit:-(result.status&0x7f));
    }
    if(const int flushed=DeviceFlush(&dataDevice))return Refuse("flush after e2fsck",flushed);
    // Never continue, or reboot into another check, unless the checker
    // actually left the filesystem marked clean.
    if(ReadState()!=LargeExt2HeaderState::Clean) {
        boot.fsck="refused";
        return Refuse("e2fsck left the filesystem marked not clean",fsckExit);
    }
    if(action==UsbSystemFsckAction::Reboot) {
        SetWindow(false);
        boot.fsck="reboot";boot.stage="filesystem-check-reboot";
        const auto power=ShutdownGetPowerCapabilities();
        if(!power.gracefulQuiescence || !power.reset || !ShutdownLaunchAllowed()) {
            boot.fsck="refused";
            return Refuse("e2fsck asked for a reboot, which is unavailable",fsckExit);
        }
        KPrintf("usb-system: e2fsck repaired BROOK_SYSTEM and asked for a reboot; restarting\n");
        BootLogoStatus(92,"Disk repaired, restarting");
        ShutdownDesktopRequest(true,ShutdownOrigin::System);
        return false;
    }
    boot.fsck="repaired";
    if(!Activate(reservedDrive))return false;
    PublishTranscript();
    return true;
}

void RepairWorker(void*) {
    const bool mounted=Repair();
    if(!mounted && !strcmp(boot.fsck,"reboot"))return;
    if(!ShutdownLaunchAllowed())return;
    if(!mounted)BootLogoStatus(92,"System disk check failed");
    if(mounted) {
        UsbSystemPrepareDesktopHome();
        const int script=ShellExecBootInit();
        if(script)KPrintf("usb-system: boot script failed after repair (%d)\n",script);
    } else ShellExecString("set wm\nset vfb none\nkconsole\n");
}
}

#if defined(BROOK_VOLUME_ENCRYPTION)
namespace {
bool brkvolNoMount;
// 12 Dec: the loader's BVK1 key names one partition. Admit exactly that
// extent (BOT or UAS; its own window and lease, never P2's), then unlock and
// mount it. Any refusal leaves the volume locked and the key wiped by
// UsbSystemBoot's guard when it returns.
void MountKeyedVolume(uint8_t* nextDrive) {
    BootVolumeKeyIdentity keyed{};
    if (IsUncertain() || !KernelBootVolumeKey().PendingIdentity(keyed)) return;
    UsbEncryptedTarget keyedTarget{};
    keyedTarget.partitionNumber = keyed.partitionNumber;
    keyedTarget.firstLba = keyed.firstLba;
    keyedTarget.sectors = keyed.sectors;
    memcpy(keyedTarget.diskGuid, keyed.diskGuid, 16);
    memcpy(keyedTarget.partitionGuid, keyed.partitionGuid, 16);
    const auto keyedAdmission = UsbSystemAdmitBrkvolTarget(keyedTarget);
    if (keyedAdmission.view) CryptVolMountUsbBacking(keyedAdmission.view, keyed, nextDrive);
    else KPrintf("usb-system: encrypted volume not admitted: %s (%s, %d)\n", keyedAdmission.stage,
                 UsbEncryptedTargetCheckName(keyedAdmission.check), keyedAdmission.error);
}
}
#endif
#if defined(BROOK_USB_SEAL_TEST_HOOKS)
// Disposable QEMU fixture only (never on hardware): try one sector write at
// each interesting place on the boot disk and report the admission result.
// Refused targets rewrite the bytes just read, so a wrongly admitted write
// would still leave the image unchanged; the host also hashes every region.
#if defined(BROOK_VOLUME_ENCRYPTION)
namespace { bool ReadLiveGpt(Device* parent,StrictGptHeader& primary,uint8_t*& entries,uint64_t& sectors); }
#endif
static void UsbSealSelfTest(Device* parent,const UsbDiskSealMap& map,uint64_t sectors) {
    if(auto* marker=VfsOpen("/etc/usb-seal-selftest",VFS_O_STREAM))VfsRelease(marker);
    else return;
    char p3Name[16],p4Name[16];
    uint32_t n=0;while(parent->name[n] && n<10){p3Name[n]=p4Name[n]=parent->name[n];++n;}
    p3Name[n]=p4Name[n]='p';p3Name[n+1]='3';p4Name[n+1]=char('0'+(map.targetEntry%10));p3Name[n+2]=p4Name[n+2]=0;
    Device* p3=DeviceFind(p3Name);
    Device* p4=map.targetEntry?DeviceFind(p4Name):nullptr;
    struct Target{const char* name;Device* device;uint64_t offset;bool pattern;};
    const Target targets[]={
        {"mbr",parent,0,false},{"gpt-primary",parent,512,false},{"gpt-entries",parent,1024,false},
        {"p1",parent,map.boot.start+512*64,false},{"p2",parent,map.system.start+512*64,false},
        {"p3",parent,map.system.start+map.system.length+(1ull<<20),false},
        {"p3-alias",p3,1ull<<20,false},{"gpt-backup",parent,(sectors-1)*512,false},
        {"p4",parent,map.target.start+4096,true},{"p4-alias",p4,8192,true},
        {"p4-straddle",parent,map.target.start-512,false},
    };
    static uint8_t sector[1024];
    for(const auto& t:targets) {
        if(!t.device){SerialPrintf("USB_SEAL_SELFTEST name=%s result=nodev\n",t.name);continue;}
        const bool straddle=t.name[1]=='4' && t.name[2]=='-' && t.name[3]=='s';
        const uint32_t bytes=straddle?1024:512;
        if(t.device->ops->read(t.device,t.offset,sector,bytes)!=int(bytes)) {
            SerialPrintf("USB_SEAL_SELFTEST name=%s result=read-failed\n",t.name);continue;
        }
        if(t.pattern) {
            constexpr char tag[]="BROOK-P4-SEAL-SELFTEST ";
            for(uint32_t i=0;i<bytes;++i)sector[i]=0;
            for(uint32_t i=0;i<sizeof(tag)-1;++i)sector[i]=uint8_t(tag[i]);
            for(uint32_t i=0;t.name[i] && i<32;++i)sector[sizeof(tag)-1+i]=uint8_t(t.name[i]);
        }
        const auto result=DeviceWriteWithAdmission(t.device,t.offset,sector,bytes);
        SerialPrintf("USB_SEAL_SELFTEST name=%s device=%s offset=%lu result=%d admission=%s\n",t.name,t.device->name,
            (unsigned long)t.offset,result.count,
            result.admission==DeviceWriteAdmission::Admitted?"admitted":
            result.admission==DeviceWriteAdmission::ExtentLease?"sealed":"other");
    }
#if defined(BROOK_VOLUME_ENCRYPTION)
    // Phase 2: the BRKVOL lane admits P4 (its own lease and xHCI window), as
    // `bridge hardware brkvol` does. Only the leased owner may then write P4;
    // the seals still refuse P3 even for that owner, and the ordinary alias
    // loses P4 to the lease.
    if(map.targetEntry) {
        const uint8_t* entryBytes=nullptr;
        StrictGptHeader gpt{};
        uint8_t* entries=nullptr;
        uint64_t diskSectors=0;
        if(ReadLiveGpt(parent,gpt,entries,diskSectors))entryBytes=entries+uint64_t(map.targetEntry-1)*gpt.entrySize;
        UsbEncryptedTarget target{};
        target.partitionNumber=map.targetEntry;
        target.firstLba=map.target.start/512;target.sectors=map.target.length/512;
        target.requireBasicData=true;
        if(entryBytes)memcpy(target.partitionGuid,entryBytes+16,16);
        if(entries)kfree(entries);
        const auto admission=UsbSystemAdmitBrkvolTarget(target);
        SerialPrintf("USB_SEAL_BRKVOL admit stage=%s error=%d view=%s\n",admission.stage,admission.error,
                     admission.view?admission.view->name:"none");
        if(admission.view) {
            struct Leased{const char* name;uint64_t offset;bool pattern;};
            const Leased leased[]={{"brkvol-p4",map.target.start+12288,true},
                {"brkvol-p3",map.system.start+map.system.length+(1ull<<20),false},
                {"brkvol-straddle",map.target.start-512,false}};
            for(const auto& t:leased) {
                const uint32_t bytes=t.offset<map.target.start?1024:512;
                if(parent->ops->read(parent,t.offset,sector,bytes)!=int(bytes))continue;
                if(t.pattern) {
                    constexpr char tag[]="BROOK-P4-SEAL-SELFTEST brkvol-p4";
                    for(uint32_t i=0;i<bytes;++i)sector[i]=0;
                    for(uint32_t i=0;i<sizeof(tag)-1;++i)sector[i]=uint8_t(tag[i]);
                }
                const int result=DeviceWriteLeased(parent,admission.view,t.offset,sector,bytes);
                SerialPrintf("USB_SEAL_SELFTEST name=%s device=%s offset=%lu result=%d admission=leased\n",t.name,
                             admission.view->name,(unsigned long)t.offset,result);
            }
            // The ordinary P4 alias after the lease: refused by the lease.
            if(p4 && p4->ops->read(p4,16384,sector,512)==512) {
                const auto result=DeviceWriteWithAdmission(p4,16384,sector,512);
                SerialPrintf("USB_SEAL_SELFTEST name=p4-alias-leased device=%s offset=16384 result=%d admission=%s\n",
                             p4->name,result.count,result.admission==DeviceWriteAdmission::Admitted?"admitted":
                             result.admission==DeviceWriteAdmission::ExtentLease?"sealed":"other");
            }
        }
    }
#endif
    if(parent->ops->ioctl)(void)parent->ops->ioctl(parent,DEVICE_IOCTL_FLUSH,nullptr);
    // Content check through the read-only automount.
    // P3's /media path follows its NTFS label (volumes.cpp).
    static const char* const files[]={"big/frag.bin","sparse/striped.bin","compressed/text.txt","small/one"};
    static uint8_t chunk[65536];
    char mediaRoot[80]{};
    if(!VolumesMountPath(DeviceFind(p3Name),mediaRoot,sizeof(mediaRoot)))SerialPrintf("USB_SEAL_FILE %s not mounted\n",p3Name);
    SerialPrintf("USB_SEAL_MOUNT %s %s\n",p3Name,mediaRoot);
    for(const char* relative:files) {
        char path[160];
        uint32_t at=0;
        for(uint32_t i=0;mediaRoot[i] && at+1<sizeof(path);++i)path[at++]=mediaRoot[i];
        if(at+1<sizeof(path))path[at++]='/';
        for(uint32_t i=0;relative[i] && at+1<sizeof(path);++i)path[at++]=relative[i];
        path[at]=0;
        Vnode* node=VfsOpen(path,VFS_O_STREAM);
        if(!node){SerialPrintf("USB_SEAL_FILE %s missing\n",path);continue;}
        BrookSha256 hash;BrookShaInit(&hash);
        uint64_t offset=0,total=0;int got;
        while((got=VfsRead(node,chunk,sizeof(chunk),&offset))>0){BrookShaAdd(&hash,chunk,uint32_t(got));total+=uint64_t(got);}
        VfsRelease(node);
        uint8_t digest[32];BrookShaFinish(&hash,digest);
        char hex[65];constexpr char digits[]="0123456789abcdef";
        for(int i=0;i<32;++i){hex[2*i]=digits[digest[i]>>4];hex[2*i+1]=digits[digest[i]&15];}
        hex[64]=0;
        SerialPrintf("USB_SEAL_FILE %s %lu %s result=%d\n",path,(unsigned long)total,hex,got);
    }
    SerialPrintf("USB_SEAL_SELFTEST done\n");
}

// Disposable QEMU fixture only: a no-mount boot normally runs just the inline
// console script; /etc/usb-seal-selftest-init runs /boot/INIT.RC instead so a
// guest test can follow the self-test.
bool UsbSealTestRunsBootInit() {
    auto* marker=VfsOpen("/etc/usb-seal-selftest-init",VFS_O_STREAM);
    if(!marker)return false;
    VfsRelease(marker);
    return true;
}
#else
bool UsbSealTestRunsBootInit() { return false; }
#endif

void UsbSystemExposeDataPartitions(uint8_t* nextDrive) {
    if(!boot.configured || !nextDrive)return;
    int refusal=0;
    auto* bootPartition=BootStickPartition(&refusal);
    uint8_t bootGuid[16];
    uint32_t bootEntry=0;
    uint64_t bootFirst=0,bootSectors=0;
    Device* parent=bootPartition?PartitionParentDevice(bootPartition):nullptr;
    if(!parent || !PartitionGptIdentity(bootPartition,bootGuid,&bootEntry,&bootFirst,&bootSectors) ||
       !ValidateGpt(parent,bootGuid,bootEntry,bootFirst,bootSectors)) {
        KPrintf("usb-system: data partitions not exposed (boot disk GPT not identified)\n");
        return;
    }
    uint8_t sector[512];
    StrictGptHeader header{};
    const uint64_t sectors=DeviceBlockCount(parent);
    if(!ReadExact(parent,512,sector,sizeof(sector)) ||
       StrictGptCheckHeader(sector,512,sectors,false,header)!=StrictGptResult::Ok)return;
    const uint32_t bytes=header.count*header.entrySize;
    auto* entries=static_cast<uint8_t*>(kmalloc(bytes));
    if(!entries)return;
    if(!ReadExact(parent,header.entriesLba*512,entries,bytes)) {kfree(entries);return;}
    const auto map=UsbDiskPlanSeals(header,entries,sectors,kRtxEncryptionTargetStartByte);
    // Seal the whole disk outside P1, P2 and the identified P4 before any
    // partition alias exists; P3 can then never be written through any path.
    DeviceWriteWindow ranges[UsbDiskSealMap::MaxSealed];
    for(uint32_t i=0;i<map.sealedCount;++i)ranges[i]={map.sealed[i].start,map.sealed[i].length};
    if(!map.valid || !map.sealedCount || !DeviceSealRanges(parent,ranges,map.sealedCount)) {
        KPrintf("usb-system: %s data partitions not exposed (seal map unavailable)\n",parent->name);
        kfree(entries);
        return;
    }
    for(uint32_t i=0;i<map.sealedCount;++i)
        KPrintf("usb-system: %s sealed bytes %lu..%lu\n",parent->name,(unsigned long)map.sealed[i].start,
                (unsigned long)(map.sealed[i].start+map.sealed[i].length));
#if defined(BROOK_VOLUME_ENCRYPTION)
    // The BRKVOL lane admits its target by the boot key; it must be this P4,
    // or its writes meet the seal (fail closed, never the other way round).
    if(encryptedBacking.Writable()) {
        const auto keyedExtent=encryptedBacking.Extent();
        if(!map.targetEntry || keyedExtent.start!=map.target.start || keyedExtent.length!=map.target.length)
            KPrintf("usb-system: WARNING admitted encrypted extent %lu+%lu is not the sealed-map P4; its writes stay refused\n",
                    (unsigned long)keyedExtent.start,(unsigned long)keyedExtent.length);
    }
#endif
    if(map.targetEntry)
        KPrintf("usb-system: %sp%u is the encryption target at byte %lu (unsealed; writes still need a USB write window)\n",
                parent->name,map.targetEntry,(unsigned long)map.target.start);
    else KPrintf("usb-system: no encryption target at byte %lu; every data partition is sealed\n",
                 (unsigned long)kRtxEncryptionTargetStartByte);
    // Entries 1 (boot) and 2 (BROOK_SYSTEM, private adapter) are never aliased here.
    for(uint32_t i=2;i<header.count;++i) {
        const uint8_t* entry=entries+uint64_t(i)*header.entrySize;
        if(StrictAllZero(entry,16))continue;
        Device* partition=GptRegisterEntry(parent,i+1,entry);
        if(!partition) {
            KPrintf("usb-system: %s entry %u not registered\n",parent->name,i+1);
            continue;
        }
        if(i+1==map.targetEntry)continue;
        if(!DeviceSealReadOnly(partition)) {
            KPrintf("usb-system: %s alias seal failed (the disk range stays sealed)\n",partition->name);
            continue;
        }
        // Mounted at /media/<NTFS label>, or /media/<device> (usb0p3) without one.
        if(NtfsProbeDevice(partition)!=NtfsProbeResult::None)(void)VolumesMountNtfs(partition,VolumeOrigin::UsbSystem);
        else KPrintf("usb-system: %s sealed read-only, not mounted (not NTFS)\n",partition->name);
    }
    kfree(entries);
#if defined(BROOK_USB_SEAL_TEST_HOOKS)
    UsbSealSelfTest(parent,map,sectors);
#endif
}

bool UsbSystemBoot(uint8_t* nextDrive) {
#if defined(BROOK_VOLUME_ENCRYPTION)
    UsbEncryptedBootKeyGuard clearBootKey{KernelBootVolumeKey()};
#endif
    auto phase=MountClockNs();
    // Identify the boot disk even when the record is unusable: the refusal must
    // not leave that disk to the volume manager as an ordinary stick.
    bootSelection=BootStickIdentifyManagedDisk(boot.parsed?record.first+record.sectors:0);
    if(!boot.parsed || !nextDrive)return Fail("record",-22);
    if(bootSelection!=BootVolumeResult::Match)
        return Fail(BootVolumeStage(bootSelection),bootSelection==BootVolumeResult::Damaged?-22:-19);
    auto* bootPartition=BootStickPartition();
    auto* parent=PartitionParentDevice(bootPartition);
    boot.disk=BootStickDiskIndex();
    uint8_t bootGuid[16];
    uint32_t bootEntry;
    uint64_t bootFirst,bootSectors;
    if(!parent || boot.disk<0 || !PartitionGptIdentity(bootPartition,bootGuid,&bootEntry,&bootFirst,&bootSectors))
        return Fail("boot-volume",-19);
    if(!ValidateGpt(parent,bootGuid,bootEntry,bootFirst,bootSectors))return Fail("gpt-identity",-22);
    disk=parent;
    bootWindow={bootFirst*512,bootSectors*512};
    systemWindow={record.first*512,record.sectors*512};
    // GSP bisect boots (/etc/usb-system-no-mount, builder --usb-system-no-mount): stop after the
    // boot-volume identity (boot updates stay allowed: disk + bootWindow are set) and before any
    // BROOK_SYSTEM access, so a forced hang and power cycle cannot leave the ext2 store dirty.
    if(auto* nm=VfsOpen("/etc/usb-system-no-mount",VFS_O_STREAM)){
        VfsRelease(nm);boot.stage="not-mounted-by-request";boot.error=0;
        // The MSC driver lets only a device that held the system window open a
        // boot-update window; mark the identified disk instead (P2 stays closed).
        if(const int identified=disk->ops->ioctl?disk->ops->ioctl(disk,DEVICE_IOCTL_USB_BOOT_IDENTIFIED,nullptr):-95)
            KPrintf("usb-system: boot disk identification for updates failed (%d); boot updates will be refused\n",identified);
        SerialPrintf("USB_SYSTEM_MAINTENANCE stage=not-mounted-by-request error=0\n");
        KPrintf("usb-system: /nix not mounted by request (/etc/usb-system-no-mount); desktop stopped, boot updates allowed\n");
#if defined(BROOK_VOLUME_ENCRYPTION)
        // BROOK_SYSTEM stays unopened: the encrypted volume (its own window
        // and lease) is the only writable extent on this disk for the boot.
        brkvolNoMount=true;
        MountKeyedVolume(nextDrive);
#endif
        return false;
    }
    uint8_t sb[1024];
    if(!ReadExact(disk,systemWindow.start+1024,sb,sizeof(sb)))return Fail("ext2-read",-5);
    const auto state=LargeExt2ClassifyHeader(sb,sizeof(sb),systemWindow.length,record.uuid,admitted);
    // /etc/usb-system-force-fsck (builder --usb-system-force-fsck): check a clean store too,
    // e.g. after a boot whose stray device DMA may have reached the page cache (27 Nov i219rx).
    VnodeStat forceMarker{};
    const bool forced=state==LargeExt2HeaderState::Clean && VfsLstatPath(UsbSystemFsckForce,&forceMarker)!=-2;
    const bool needsCheck=state==LargeExt2HeaderState::NeedsCheck || forced;
    if(needsCheck) {
        boot.dirty=!forced;
        if(forced)KPrintf("usb-system: BROOK_SYSTEM is clean; checking it anyway (%s)\n",UsbSystemFsckForce);
        else KPrintf("usb-system: BROOK_SYSTEM was not cleanly unmounted\n");
        if(!PrepareChecker()) {
            if(forced)return Fail("forced-filesystem-check-unavailable",-117);
            return Fail("needs-filesystem-check",-117);
        }
    } else if(state!=LargeExt2HeaderState::Clean)return Fail("ext2-identity",-22);
    WritableDesktopFailure details{};
    VnodeStat target{};
    if(!Ext2DriveAvailable(*nextDrive) || !WritableDesktopPrepareDirect(&details) ||
       VfsLstatPath("/nix",&target) || !target.isDir || target.isSymlink) {
        ReleaseChecker();
        return Fail("mount-target",details.status?details.status:-22);
    }

    admissionUs=(MountClockNs()-phase)/1000;phase=MountClockNs();
    const auto requestedUas = BootFeatureOverride(kUsbUasFeature);
    UsbSystemTransportPolicy selected{};
    selected.allowUas = features::ResolveBootSwitch(requestedUas, uasImage);
    const int transport = UsbSystemSelectTransport(disk, bool(requestedUas.data), selected);
    const auto identifyStart=MountClockNs();
    if(transport && transport!=-95) {ReleaseChecker();return Fail("storage-transport",transport);}
    // The extent must classify exactly as it did before the transport change.
    if((!transport || selected.observed != UsbSystemTransport::Unknown) &&
       (!ValidateGpt(disk,bootGuid,bootEntry,bootFirst,bootSectors) || ReadState()!=state)) {
        ReleaseChecker();
        return Fail("storage-transport-identity",-22);
    }

    transportPolicy = selected;
    transportIdentityUs=(MountClockNs()-identifyStart)/1000;
    transportUs=(MountClockNs()-phase)/1000;
    const BlockWriteLease lease{reinterpret_cast<uintptr_t>(disk),reinterpret_cast<uintptr_t>(&dataDevice),
        systemWindow.start,systemWindow.length};
    bool owned=DeviceRegister(&dataDevice);
    if(owned && !DeviceInstallBootWriteLeases(&lease,1)) {DeviceUnregister(&dataDevice);owned=false;}
    if(!owned) {ReleaseChecker();return Fail("session-begin",-16);}
    const uint8_t drive=(*nextDrive)++;
    if(needsCheck) {
        // e2fsck needs the scheduler. UsbSystemStartRepair runs it, then
        // mounts and starts the boot script, or keeps the refusal.
        reservedDrive=drive;fsckPending=true;
        boot.stage="filesystem-check";boot.fsck="pending";
#if defined(BROOK_VOLUME_ENCRYPTION)
        // 13 Dec: the encrypted volume has its own extent, lease and check;
        // mount (or schedule its check) now, while the boot key is pending.
        // Previously a BROOK_SYSTEM repair boot never mounted /mnt/crypt.
        MountKeyedVolume(nextDrive);
#endif
        return false;
    }
    const bool activated = Activate(drive);
#if defined(BROOK_VOLUME_ENCRYPTION)
    if (activated && !needsCheck) MountKeyedVolume(nextDrive);
#endif
    return activated;
}

#if defined(BROOK_VOLUME_ENCRYPTION)
namespace {
// Both GPT copies, validated and compared. entries is kmalloc'd (caller frees).
bool ReadLiveGpt(Device* parent,StrictGptHeader& primary,uint8_t*& entries,uint64_t& sectors) {
    entries=nullptr;
    if(!parent || DeviceBlockSize(parent)!=512)return false;
    sectors=DeviceBlockCount(parent);
    if(sectors<68 || sectors>uint64_t(0xffffffffu)+1)return false;
    uint8_t sector[512];
    StrictGptHeader backup{};
    if(!ReadExact(parent,0,sector,sizeof(sector)) ||
       StrictGptProtectiveMbr(sector,sectors)!=StrictMbrResult::Protective ||
       !ReadExact(parent,512,sector,sizeof(sector)) ||
       StrictGptCheckHeader(sector,512,sectors,false,primary)!=StrictGptResult::Ok ||
       !ReadExact(parent,(sectors-1)*512,sector,sizeof(sector)) ||
       StrictGptCheckHeader(sector,512,sectors,true,backup)!=StrictGptResult::Ok ||
       primary.count!=backup.count || primary.entrySize!=backup.entrySize)return false;
    const uint32_t bytes=primary.count*primary.entrySize;
    entries=static_cast<uint8_t*>(kmalloc(2*bytes));
    if(!entries)return false;
    if(ReadExact(parent,primary.entriesLba*512,entries,bytes) &&
       ReadExact(parent,backup.entriesLba*512,entries+bytes,bytes) &&
       StrictGptCheckCopies(primary,entries,backup,entries+bytes,bytes)==StrictGptResult::Ok)return true;
    kfree(entries);
    entries=nullptr;
    return false;
}
KMutex brkvolAdmissionLock;
bool brkvolAdmissionLockReady;
}

UsbBrkvolAdmission UsbSystemAdmitBrkvolTarget(const UsbEncryptedTarget& target) {
    UsbBrkvolAdmission out{};
    if(!__atomic_exchange_n(&brkvolAdmissionLockReady,true,__ATOMIC_ACQ_REL))KMutexInit(&brkvolAdmissionLock);
    KMutexLock(&brkvolAdmissionLock);
    auto finish=[&](const char* stage,int error){out.stage=stage;out.error=error;KMutexUnlock(&brkvolAdmissionLock);return out;};
    // A managed /nix boot (ready), a no-mount boot that left BROOK_SYSTEM
    // unopened (/etc/usb-system-no-mount), or a boot whose BROOK_SYSTEM waits
    // for its own e2fsck (fsckPending, 13 Dec): all have the checked boot GPT.
    if(!disk || !(ready || brkvolNoMount || fsckPending) || IsUncertain())return finish("system-not-ready",-19);
    if(auto* view=encryptedBacking.View()) {
        const auto extent=encryptedBacking.Extent();
        if(extent.start!=target.firstLba*512 || extent.length!=target.sectors*512)return finish("other-target-admitted",-16);
    }
    StrictGptHeader gpt{};
    uint8_t* entries=nullptr;
    uint64_t sectors=0;
    if(!ReadLiveGpt(disk,gpt,entries,sectors))return finish("gpt",-22);
    const DeviceWriteWindow protect[]={systemWindow,bootWindow};
    out.check=UsbEncryptedCheckTarget(gpt,entries,sectors,target,protect,2);
    kfree(entries);
    if(out.check!=UsbEncryptedTargetCheck::Ok)return finish("target",-22);
    if(encryptedBacking.Writable()) {out.view=encryptedBacking.View();return finish("already-admitted",0);}
    BootVolumeKeyIdentity id{};
    id.partitionNumber=target.partitionNumber;id.firstLba=target.firstLba;id.sectors=target.sectors;
    Device* view=encryptedBacking.View();
    if(!view)view=encryptedBacking.Bind(disk,id,true);
    if(!view)return finish("bind",-22);
    if(!DeviceIsRegistered(view) && !DeviceRegister(view))return finish("register",-16);
    // Lease first: from here no ordinary alias (e.g. a probed usbNpM device)
    // may write the extent. Then open the driver window for the leased owner.
    const auto extent=encryptedBacking.Extent();
    const BlockWriteLease lease{reinterpret_cast<uintptr_t>(disk),reinterpret_cast<uintptr_t>(view),
        extent.start,extent.length};
    bool leased=false;
    for(int attempt=0;attempt<200 && !leased;++attempt) {
        leased=DeviceInstallBootWriteLeases(&lease,1);
        if(!leased && SchedulerIsRunning())SchedulerSleepMs(5);
        else if(!leased)break;
    }
    if(!leased)return finish("lease",-16);
    DeviceWriteWindow window=extent;
    const int opened=disk->ops->ioctl(disk,DEVICE_IOCTL_USB_ENCRYPTED_WINDOW,&window);
    if(opened)return finish("window",opened);
    const UsbEncryptedWriteOps writeOps{DeviceWriteLeased,DeviceUsbUnmapLeased,DeviceFlush};
    if(!encryptedBacking.EnableWrites(writeOps))return finish("enable",-22);
    KPrintf("usb-system: encrypted volume target admitted: entry %u lba %lu sectors %lu\n",target.partitionNumber,
            static_cast<unsigned long>(target.firstLba),static_cast<unsigned long>(target.sectors));
    out.view=view;
    return finish("admitted",0);
}

void UsbSystemBrkvolReceipt(UsbBrkvolReceipt& out) {
    out={};
    if(!disk || !(ready || brkvolNoMount)){out.stage="system-not-ready";out.error=-19;return;}
    out.identityError=disk->ops->ioctl(disk,DEVICE_IOCTL_USB_IDENTITY,&out.identity);
    out.blockSize=DeviceBlockSize(disk);
    StrictGptHeader gpt{};
    uint8_t* entries=nullptr;
    if(!ReadLiveGpt(disk,gpt,entries,out.sectors)){out.stage="gpt";out.error=-22;return;}
    out.bothCopiesValid=true;
    memcpy(out.diskGuid,gpt.diskGuid,16);
    uint8_t* probe=static_cast<uint8_t*>(kmalloc(4096));
    for(uint32_t i=0;i<gpt.count && out.entryCount<16;++i) {
        const uint8_t* e=entries+uint64_t(i)*gpt.entrySize;
        if(StrictAllZero(e,16))continue;
        auto& r=out.entries[out.entryCount++];
        r.number=i+1;
        memcpy(r.type,e,16);memcpy(r.guid,e+16,16);
        r.first=StrictLe64(e+32);r.last=StrictLe64(e+40);
        for(unsigned c=0;c<36;++c){const uint16_t u=uint16_t(e[56+2*c]|(e[57+2*c]<<8));r.name[c]=u>=0x20&&u<0x7f?char(u):(u?'?':0);if(!u)break;}
        r.system=r.first*512==systemWindow.start;
        r.boot=r.first*512==bootWindow.start;
        r.basicData=UsbSystemBytesMatch(e,UsbBasicDataType,16);
        const char* sig="unread";
        if(probe && r.last>=r.first+8 && ReadExact(disk,r.first*512,probe,4096)) {
            sig="other";
            if(StrictAllZero(probe,4096))sig="zero";
            else if(!memcmp(probe,"BRKVOL1",7))sig="brkvol1";
            else if(!memcmp(probe+3,"NTFS    ",8))sig="ntfs";
            else if(probe[1080]==0x53 && probe[1081]==0xef)sig="ext2";
            else if(!memcmp(probe+82,"FAT32   ",8) || !memcmp(probe+54,"FAT",3))sig="fat";
            else if(!memcmp(probe+3,"-FVE-FS-",8))sig="bitlocker";
        }
        unsigned n=0;while(sig[n] && n<15){r.signature[n]=sig[n];++n;}
    }
    if(probe)kfree(probe);
    kfree(entries);
    if(encryptedBacking.Writable()) {
        const auto x=encryptedBacking.Extent();
        out.targetAdmitted=true;out.targetFirst=x.start/512;out.targetSectors=x.length/512;
    }
    out.stage="ok";
}
#endif

bool UsbSystemRepairPending() {return fsckPending;}

bool UsbSystemStartRepair() {
    if(!fsckPending || !checker.data)return false;
    fsckPending=false;
    auto* worker=KernelThreadCreate("usb_system_fsck",RepairWorker,nullptr);
    if(!worker)return Refuse("cannot start the repair thread",-12);
    SchedulerAddProcess(worker);
    return true;
}

bool UsbSystemAllowsBootUpdates(Device* parent,uint64_t start,uint64_t length) {
    return !boot.configured || (disk && parent==disk && start==bootWindow.start && length==bootWindow.length);
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
bool UsbSystemPairingBackingAvailable() {
    return pairingBacking.Available(
        SchedulerIsRunning(), ShutdownLaunchAllowed(),
        __atomic_load_n(&open,__ATOMIC_ACQUIRE),
        __atomic_load_n(&uncertain,__ATOMIC_ACQUIRE),
        __atomic_load_n(&finalAttempted,__ATOMIC_ACQUIRE));
}

uint64_t UsbSystemPairingCheckedVolume() {
    return UsbSystemPairingBackingAvailable() ? pairingBacking.Publication() : 0;
}

Vnode* UsbSystemPairingOpenRoot() {
    if (!UsbSystemPairingBackingAvailable()) return nullptr;
    VfsPath initial{}, mounted{};
    if (VfsPathRoot(&initial)) return nullptr;
    const int resolve=VfsPathResolve(initial,initial,"/nix",&mounted,false);
    VfsPathRelease(initial);
    VnodeStat entry{};
    constexpr uint16_t UnsafeMode=07022;
    Vnode* root=nullptr;
    if (!resolve && pairingBacking.MatchesMount(VfsPathMountId(mounted)) &&
        !VfsPathStat(mounted,&entry) && entry.isDir && !entry.isSymlink &&
        !entry.uid && !entry.gid && !(entry.mode & UnsafeMode)) {
        int error=0;
        root=VfsPathOpen(mounted,VFS_O_READ,&error);
    }
    VfsPathRelease(mounted);
    if (root && !UsbSystemPairingBackingAvailable()) {
        VfsRelease(root);
        root=nullptr;
    }
    return root;
}
#endif

int UsbSystemFinalSync(int syncError) {
    if(!ready)return syncError;
    const int error=syncError?syncError:IsUncertain()?-5:session.Finish(SessionIo(),DeviceFinalSyncOwner());
    __atomic_store_n(&finalError,error,__ATOMIC_RELEASE);
    __atomic_store_n(&finalAttempted,true,__ATOMIC_RELEASE);
    if(!error)__atomic_store_n(&clean,true,__ATOMIC_RELEASE);
    WritableDesktopDirectFinalResult(error,session.cleanAttempted);
    SerialPrintf("USB_SYSTEM_FINAL_SYNC result=%d clean=%u\n",error,error?0u:1u);
    return error;
}

bool UsbSystemTiming(UsbStorageTiming* out) {
    if(!disk || disk->ops->ioctl(disk,DEVICE_IOCTL_USB_STORAGE_TIMING,out))return false;
    for(unsigned i=0;i<UsbReadSourceCount;++i) {
        for(unsigned j=0;j<UsbReadBuckets;++j)
            out->readsBySource[i].requests[j]=__atomic_load_n(&sources[i].requests[j],__ATOMIC_RELAXED);
        out->readsBySource[i].bytes=__atomic_load_n(&sources[i].bytes,__ATOMIC_RELAXED);
    }
    out->admissionUs=admissionUs;out->transportUs=transportUs;
    out->transportIdentityUs=transportIdentityUs;
    out->sessionUs=sessionUs;out->mountUs=mountUs;
    return true;
}
int UsbSystemBenchRead(uint64_t at,void* data,uint32_t bytes) {
    if(!ready || IsUncertain())return -19;
    return ReadTagged(at,data,bytes,UsbReadSource::Bench);
}

UsbSystemStatus UsbSystemRead() {
    auto out=boot;
    out.window=__atomic_load_n(&open,__ATOMIC_ACQUIRE);
    out.uncertain=IsUncertain();
    out.window=out.window && !out.uncertain;
    out.finalError=__atomic_load_n(&finalError,__ATOMIC_ACQUIRE);
    out.finalAttempted=__atomic_load_n(&finalAttempted,__ATOMIC_ACQUIRE);
    out.clean=__atomic_load_n(&clean,__ATOMIC_ACQUIRE);
    out.dirty=out.dirty && !out.clean;
    out.reads=__atomic_load_n(&reads,__ATOMIC_RELAXED);
    out.writes=__atomic_load_n(&writes,__ATOMIC_RELAXED);
    out.flushes=__atomic_load_n(&flushes,__ATOMIC_RELAXED);
    out.errors=__atomic_load_n(&errors,__ATOMIC_RELAXED);
    out.fsckExit=fsckExit;
    return out;
}
}
