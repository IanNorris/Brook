#include "gpt.h"
#include "device_storage_policy.h"
#include "partition_bounds.h"
#include "strict_gpt_inventory.h"
#include "kprintf.h"
#include "serial.h"
#include "memory/heap.h"
#if defined(BROOK_VOLUME_ENCRYPTION)
#include "boot_volume_key.h"
#endif

// GPT on-disk structures (LBA 1 = primary header, LBA 2+ = entries).

namespace brook {

struct [[gnu::packed]] GptHeader {
    uint64_t signature;         // "EFI PART" = 0x5452415020494645
    uint32_t revision;
    uint32_t headerSize;
    uint32_t headerCrc32;
    uint32_t reserved;
    uint64_t myLba;
    uint64_t alternateLba;
    uint64_t firstUsableLba;
    uint64_t lastUsableLba;
    GptGuid  diskGuid;
    uint64_t partitionEntryLba;
    uint32_t numberOfPartEntries;
    uint32_t sizeOfPartEntry;
    uint32_t partEntryCrc32;
};

struct [[gnu::packed]] GptEntry {
    GptGuid  typeGuid;
    GptGuid  uniqueGuid;
    uint64_t startLba;
    uint64_t endLba;        // inclusive
    uint64_t attributes;
    uint16_t name[36];      // UTF-16LE
};

static_assert(sizeof(GptHeader) == 92, "GPT header size mismatch");
static_assert(sizeof(GptEntry) == 128, "GPT entry size mismatch");

static constexpr uint64_t GPT_SIGNATURE = 0x5452415020494645ULL; // "EFI PART"

// ---- Partition sub-device ----
// Each partition device stores a reference to the parent and an LBA offset/length.

struct PartitionPriv {
    Device*  parent;
    uint64_t startByte;
    uint64_t lengthBytes;
    char     name[16];   // "usb0p1", etc.
    uint8_t  uniqueGuid[16]; // GPT unique partition GUID (zero for MBR)
    uint32_t entryNumber;    // 1-based GPT entry index (0 for MBR)
    char     gptName[37];    // GPT partition name, ASCII subset of UTF-16LE (else '?')
};

// We statically allocate up to GPT_MAX_PARTITIONS * MAX_DEVICES worth of
// partition descriptors.  For simplicity, a single flat pool.
static constexpr uint32_t PART_POOL_SIZE = 64;
static PartitionPriv s_partPool[PART_POOL_SIZE];
static Device        s_partDevices[PART_POOL_SIZE];
static uint32_t      s_partPoolNext = 0;

static int PartRead(Device* dev, uint64_t offset, void* buf, uint64_t len)
{
    auto* pp = static_cast<PartitionPriv*>(dev->priv);
    uint64_t physical,amount;
    if(!PartitionIoSpan(pp->startByte,pp->lengthBytes,offset,len,physical,amount))return -22;
    return pp->parent->ops->read(pp->parent,physical,buf,amount);
}

static DeviceWriteResult PartWriteResult(Device* dev, uint64_t offset, const void* buf, uint64_t len)
{
    auto* pp = static_cast<PartitionPriv*>(dev->priv);
    uint64_t physical,amount;
    if(!PartitionIoSpan(pp->startByte,pp->lengthBytes,offset,len,physical,amount))
        return {-22,DeviceWriteAdmission::Admitted};
    return DeviceWriteWithAdmission(pp->parent,physical,buf,amount);
}

static int PartWrite(Device* dev, uint64_t offset, const void* buf, uint64_t len)
{
    return PartWriteResult(dev,offset,buf,len).count;
}

static uint64_t PartBlockCount(Device* dev)
{
    auto* pp = static_cast<PartitionPriv*>(dev->priv);
    return pp->lengthBytes / 512;
}

static uint32_t PartBlockSize(Device* /*dev*/)
{
    return 512;
}

static int PartIoctl(Device* dev, uint32_t cmd, void* /*arg*/)
{
    auto* parent = static_cast<PartitionPriv*>(dev->priv)->parent;
    if (cmd == DEVICE_IOCTL_READ_ONLY)
        return parent->ops && parent->ops->ioctl ? parent->ops->ioctl(parent, cmd, nullptr) : -95;
    if (cmd != DEVICE_IOCTL_FLUSH) return -95;
    return DeviceFlush(parent);
}

static BlockDeviceOps s_partOps = {
    .read        = PartRead,
    .write       = PartWrite,
    .ioctl       = PartIoctl,
    .close       = nullptr,
    .block_count = PartBlockCount,
    .block_size  = PartBlockSize,
};

bool PartitionWriteWithAdmission(Device* dev, uint64_t offset, const void* buf,
                                 uint64_t len, DeviceWriteResult& result)
{
    if(dev->ops!=reinterpret_cast<const DeviceOps*>(&s_partOps))return false;
    result=PartWriteResult(dev,offset,buf,len);
    return true;
}

Device* GptRegisterCheckedPartition(Device* parent, const uint8_t guid[16],
                                    uint32_t entry, uint64_t firstLba, uint64_t sectors)
{
    if (!DeviceGenericStorageEnabled() || !parent || !guid || !entry || entry > 128 || !sectors ||
        s_partPoolNext >= PART_POOL_SIZE || DeviceBlockSize(parent) != 512)
        return nullptr;
    const uint64_t diskSectors = DeviceBlockCount(parent);
    if (firstLba >= diskSectors || sectors > diskSectors - firstLba ||
        firstLba + sectors > (~uint64_t{0}) / 512)
        return nullptr;

    PartitionPriv& part = s_partPool[s_partPoolNext];
    part = {};
    part.parent = parent;
    part.startByte = firstLba * 512;
    part.lengthBytes = sectors * 512;
    part.entryNumber = entry;
    __builtin_memcpy(part.uniqueGuid, guid, sizeof(part.uniqueGuid));
    uint32_t nameLength = 0;
    while (nameLength < 10 && parent->name[nameLength]) {
        part.name[nameLength] = parent->name[nameLength];
        ++nameLength;
    }
    part.name[nameLength++] = 'p';
    if (entry >= 100)
        part.name[nameLength++] = '0' + entry / 100;
    if (entry >= 10)
        part.name[nameLength++] = '0' + (entry / 10) % 10;
    part.name[nameLength] = '0' + entry % 10;

    Device& device = s_partDevices[s_partPoolNext];
    device = {reinterpret_cast<const DeviceOps*>(&s_partOps), part.name, DeviceType::Block, &part};
    install_boot::PartUuid uuid{};
    __builtin_memcpy(uuid.bytes, guid, sizeof(uuid.bytes));
    if (!DeviceRegisterGptAlias(&device, {parent, entry, uuid, {part.startByte, part.lengthBytes}}))
        return nullptr;
    ++s_partPoolNext;
    return &device;
}

Device* PartitionPoolParent(const Device* partition) {
    const uint32_t used=__atomic_load_n(&s_partPoolNext,__ATOMIC_ACQUIRE);
    for(uint32_t i=0;i<used && i<PART_POOL_SIZE;++i)
        if(partition==&s_partDevices[i])return s_partPool[i].parent;
    return nullptr;
}

Device* PartitionParentDevice(Device* partition) {
    if(!partition || !DeviceIsRegistered(partition))return nullptr;
    for(uint32_t i=0;i<s_partPoolNext;++i) {
        if(partition!=&s_partDevices[i])continue;
        const bool ownOps = partition->ops == reinterpret_cast<const DeviceOps*>(&s_partOps);
        // Generic storage: checked aliases, or partitions of a removable disk
        // the volume manager released from the generic policy.
        const bool registered = DeviceGenericStorageEnabled() ?
            (DeviceIsRegisteredGptAlias(partition) || (ownOps && DeviceGenericRemovable(partition))) : ownOps;
        if(!registered || partition->priv!=&s_partPool[i])return nullptr;
        Device* parent=s_partPool[i].parent;
        return parent && DeviceIsRegistered(parent)?parent:nullptr;
    }
    return nullptr;
}

bool PartitionExtent(Device* partition, uint64_t* startByte, uint64_t* lengthBytes) {
    if(!PartitionParentDevice(partition))return false;
    auto* pp=static_cast<PartitionPriv*>(partition->priv);
    *startByte=pp->startByte;*lengthBytes=pp->lengthBytes;
    return true;
}

bool PartitionGptName(Device* partition, char out[37]) {
    if(!PartitionParentDevice(partition))return false;
    auto* pp=static_cast<PartitionPriv*>(partition->priv);
    if(!pp->entryNumber)return false;
    __builtin_memcpy(out,pp->gptName,37);
    return true;
}

bool PartitionGptIdentity(Device* partition, uint8_t guid[16], uint32_t* entryNumber,
                          uint64_t* firstLba, uint64_t* sectors) {
    if(!PartitionParentDevice(partition))return false;
    auto* pp=static_cast<PartitionPriv*>(partition->priv);
    if(!pp->entryNumber)return false;
    __builtin_memcpy(guid,pp->uniqueGuid,16);
    *entryNumber=pp->entryNumber;*firstLba=pp->startByte/512;*sectors=pp->lengthBytes/512;
    return true;
}

static bool GuidIsZero(const GptGuid& g)
{
    return g.data1 == 0 && g.data2 == 0 && g.data3 == 0 &&
           *(uint64_t*)g.data4 == 0;
}

static bool GuidEquals(const GptGuid& a, const GptGuid& b)
{
    return a.data1 == b.data1 && a.data2 == b.data2 && a.data3 == b.data3 &&
           *(uint64_t*)a.data4 == *(uint64_t*)b.data4;
}

static int ProbeGpt(Device* parentDev,bool includeEsp)
{
    if (!parentDev || !parentDev->ops || !parentDev->ops->read)
        return 0;

    // Read LBA 1 (GPT header).  Assume 512-byte sectors.
    alignas(16) uint8_t headerBuf[512];
    int n = parentDev->ops->read(parentDev, 512, headerBuf, 512);
    if (n < 512)
        return 0;

    auto* hdr = reinterpret_cast<GptHeader*>(headerBuf);
    if (hdr->signature != GPT_SIGNATURE)
        return 0;


    SerialPrintf("gpt: valid GPT on %s — %u entries\n",
                 parentDev->name, hdr->numberOfPartEntries);

    uint32_t entryCount = hdr->numberOfPartEntries;
    if (entryCount > GPT_MAX_PARTITIONS)
        entryCount = GPT_MAX_PARTITIONS;

    uint32_t entrySize = hdr->sizeOfPartEntry;
    if (entrySize < sizeof(GptEntry))
        entrySize = sizeof(GptEntry);

    // Read partition entries (starting at partitionEntryLba).
    // They may span multiple sectors.
    uint64_t entryBytes = static_cast<uint64_t>(entryCount) * entrySize;
    uint64_t entryOffset = hdr->partitionEntryLba * 512;

    // Read up to 16KB at a time (stack buffer).
    alignas(16) uint8_t entryBuf[16384];
    if (entryBytes > sizeof(entryBuf))
        entryBytes = sizeof(entryBuf);

    n = parentDev->ops->read(parentDev, entryOffset, entryBuf, entryBytes);
    if (n < static_cast<int>(entrySize))
        return 0;

    uint32_t registered = 0;
    uint32_t partIdx = 0;

    for (uint32_t i = 0; i < entryCount && s_partPoolNext < PART_POOL_SIZE; ++i)
    {
        if(uint64_t(i)*entrySize+sizeof(GptEntry)>static_cast<uint64_t>(n))break;
        auto* entry = reinterpret_cast<GptEntry*>(entryBuf + i * entrySize);
        const uint64_t sectors=DeviceBlockCount(parentDev)*(DeviceBlockSize(parentDev)/512);
        if(entry->startLba>entry->endLba || entry->endLba>=sectors ||
           entry->endLba>~uint64_t{0}/512-1)continue;

        // Skip empty entries.
        if (GuidIsZero(entry->typeGuid))
            continue;

        // Skip the EFI System Partition (bootloader-only, kernel doesn't need it).
        if (!includeEsp && GuidEquals(entry->typeGuid, GPT_TYPE_EFI_SYSTEM))
            continue;

        partIdx++;

        uint64_t startByte = entry->startLba * 512;
        uint64_t endByte   = (entry->endLba + 1) * 512;

        // Allocate from pool.
        uint32_t slot = s_partPoolNext++;
        PartitionPriv& pp = s_partPool[slot];
        pp.parent      = parentDev;
        pp.startByte   = startByte;
        pp.lengthBytes = endByte - startByte;
        __builtin_memcpy(pp.uniqueGuid, &entry->uniqueGuid, 16);
        pp.entryNumber = i + 1;
        for (uint32_t c = 0; c < 36; ++c) {
            const uint16_t u = entry->name[c];
            pp.gptName[c] = u == 0 ? 0 : (u >= 0x20 && u < 0x7f) ? char(u) : '?';
            if (!u) break;
        }
        pp.gptName[36] = 0;

        // Name: "<parent>p<N>"
        const char* pn = parentDev->name;
        uint32_t ni = 0;
        while (pn[ni] && ni < 10) { pp.name[ni] = pn[ni]; ni++; }
        pp.name[ni++] = 'p';
        if (partIdx >= 10) pp.name[ni++] = '0' + (partIdx / 10);
        pp.name[ni++] = '0' + (partIdx % 10);
        pp.name[ni] = '\0';

        Device& d = s_partDevices[slot];
        d.ops  = reinterpret_cast<const DeviceOps*>(&s_partOps);
        d.name = pp.name;
        d.type = DeviceType::Block;
        d.priv = &pp;

        install_boot::PartUuid uuid{};
        __builtin_memcpy(uuid.bytes, pp.uniqueGuid, sizeof(uuid.bytes));
        if (DeviceRegisterGptAlias(&d, {parentDev, pp.entryNumber, uuid,
                                       {pp.startByte, pp.lengthBytes}}))
        {
            SerialPrintf("gpt:   %s — LBA %lu..%lu (%lu MB)\n",
                         pp.name,
                         (unsigned long)entry->startLba,
                         (unsigned long)entry->endLba,
                         (unsigned long)((endByte - startByte) / (1024 * 1024)));
            registered++;
        }
    }

    return registered;
}

Device* GptRegisterEntry(Device* parentDev, uint32_t entryNumber, const uint8_t* entry) {
    if (!parentDev || !parentDev->name || !entry || !entryNumber || entryNumber > 99 || s_partPoolNext >= PART_POOL_SIZE)
        return nullptr;
    GptEntry e;
    __builtin_memcpy(&e, entry, sizeof(e));
    const uint64_t sectors = DeviceBlockCount(parentDev) * (DeviceBlockSize(parentDev) / 512);
    if (GuidIsZero(e.typeGuid) || e.startLba > e.endLba || e.endLba >= sectors) return nullptr;
    char name[16];
    uint32_t ni = 0;
    while (parentDev->name[ni] && ni < 10) { name[ni] = parentDev->name[ni]; ++ni; }
    name[ni++] = 'p';
    if (entryNumber >= 10) name[ni++] = char('0' + entryNumber / 10);
    name[ni++] = char('0' + entryNumber % 10);
    name[ni] = 0;
    const uint32_t slot = s_partPoolNext++;
    PartitionPriv& pp = s_partPool[slot];
    pp.parent = parentDev;
    pp.startByte = e.startLba * 512;
    pp.lengthBytes = (e.endLba + 1 - e.startLba) * 512;
    __builtin_memcpy(pp.uniqueGuid, &e.uniqueGuid, 16);
    pp.entryNumber = entryNumber;
    for (uint32_t c = 0; c < 36; ++c) {
        const uint16_t u = e.name[c];
        pp.gptName[c] = u == 0 ? 0 : (u >= 0x20 && u < 0x7f) ? char(u) : '?';
        if (!u) break;
    }
    pp.gptName[36] = 0;
    __builtin_memcpy(pp.name, name, ni + 1);
    Device& d = s_partDevices[slot];
    d.ops = reinterpret_cast<const DeviceOps*>(&s_partOps);
    d.name = pp.name;
    d.type = DeviceType::Block;
    d.priv = &pp;
    if (!DeviceRegister(&d)) {   // duplicate name or full table: return the slot (boot is single-threaded)
        if (s_partPoolNext == slot + 1) --s_partPoolNext;
        return nullptr;
    }
    SerialPrintf("gpt:   %s — LBA %lu..%lu (%lu MB)\n", pp.name, (unsigned long)e.startLba,
                 (unsigned long)e.endLba, (unsigned long)(pp.lengthBytes / (1024 * 1024)));
    return &d;
}

uint32_t GptProbeDevice(Device* parentDev,bool includeEsp) {
    return ProbeGpt(parentDev,includeEsp);
}

namespace {
struct BootInventory {
    uint32_t occurrences=0;
    GptBootMatch exact{};
};

bool ReadBootInventory(Device* parent,const GptBootIdentity& identity,BootInventory& result) {
    if(!parent || parent->type!=DeviceType::Block || !parent->ops || !parent->ops->read)return false;
    const auto* ops=reinterpret_cast<const BlockDeviceOps*>(parent->ops);
    if(!ops->block_size || !ops->block_count || DeviceBlockSize(parent)!=512)return false;
    const uint64_t sectors=DeviceBlockCount(parent);
    if(sectors<2 || sectors>~uint64_t{0}/512)return false;
    const auto read=[&](uint64_t lba,void* data,uint32_t bytes) {
        return parent->ops->read(parent,lba*512,data,bytes)==int(bytes);
    };
    alignas(16) uint8_t mbr[512],primarySector[512],backupSector[512];
    if(!read(0,mbr,sizeof(mbr)) || !read(1,primarySector,sizeof(primarySector)) ||
       !read(sectors-1,backupSector,sizeof(backupSector)))return false;
    const auto mbrKind=StrictGptProtectiveMbr(mbr,sectors);
    const bool primaryGpt=StrictLe64(primarySector)==GPT_SIGNATURE;
    const bool backupGpt=StrictLe64(backupSector)==GPT_SIGNATURE;
    if(mbrKind==StrictMbrResult::Missing && !primaryGpt && !backupGpt) {
        // Only a validated ordinary primary MBR can be excluded without GPT.
        MbrPartition partitions[4]{};
        return MbrPartitions(mbr,sectors,partitions)>0;
    }
    if(mbrKind!=StrictMbrResult::Protective || !primaryGpt || !backupGpt)return false;

    StrictGptHeader primary{},backup{};
    if(StrictGptCheckHeader(primarySector,512,sectors,false,primary)!=StrictGptResult::Ok ||
       StrictGptCheckHeader(backupSector,512,sectors,true,backup)!=StrictGptResult::Ok ||
       primary.count!=backup.count || primary.entrySize!=backup.entrySize)return false;
    const uint32_t bytes=primary.count*primary.entrySize;
    auto* entries=static_cast<uint8_t*>(kmalloc(2*bytes));
    if(!entries)return false;
    const bool valid=read(primary.entriesLba,entries,bytes) &&
        read(backup.entriesLba,entries+bytes,bytes) &&
        StrictGptCheckCopies(primary,entries,backup,entries+bytes,bytes)==StrictGptResult::Ok;
    if(valid) {
        for(uint32_t i=0;i<primary.count;++i) {
            const auto* entry=entries+uint64_t(i)*primary.entrySize;
            if(StrictAllZero(entry,16))continue;
            bool same=true;
            for(uint32_t j=0;j<16;++j)if(entry[16+j]!=identity.guid[j])same=false;
            if(!same)continue;
            ++result.occurrences;
            if(i+1==identity.entry && StrictLe64(entry+32)==identity.first &&
               StrictLe64(entry+40)-identity.first+1==identity.sectors) {
                result.exact.parent=parent;
                __builtin_memcpy(result.exact.entry,entry,sizeof(result.exact.entry));
            }
        }
    }
    kfree(entries);
    return valid;
}
}

GptBootScanResult GptSelectManagedBoot(const GptBootIdentity& identity,
                                      Device* const* parents,uint32_t count,GptBootMatch& match) {
    match={};
    if(identity.entry!=1 || StrictAllZero(identity.guid,16) || !identity.first || !identity.sectors ||
       identity.first>~uint64_t{0}/512 || identity.sectors>~uint64_t{0}/512-identity.first)
        return GptBootScanResult::Missing;
    BootInventory inventory{};
    bool complete=true;
    for(uint32_t i=0;i<count;++i) {
        if(!ReadBootInventory(parents[i],identity,inventory)) {
            SerialPrintf("usb-system: incomplete GPT scan on %s\n",parents[i]?parents[i]->name:"unknown");
            complete=false;
        }
    }
    if(!complete)return GptBootScanResult::Indeterminate;
    if(inventory.occurrences>1)return GptBootScanResult::Ambiguous;
    if(inventory.occurrences!=1 || !inventory.exact.parent)return GptBootScanResult::Missing;
    match=inventory.exact;
    return GptBootScanResult::Match;
}

uint32_t MbrProbeDevice(Device* parentDev) {
    if(DeviceGenericStorageEnabled() && !DeviceGenericRemovable(parentDev))return 0;
    if(!parentDev || parentDev->type!=DeviceType::Block || !parentDev->ops || !parentDev->ops->read)return 0;
    const uint64_t blocks=DeviceBlockCount(parentDev);const uint32_t blockSize=DeviceBlockSize(parentDev);
    if(blockSize<512 || blocks>~uint64_t{0}/blockSize)return 0;
    uint8_t sector[512];if(parentDev->ops->read(parentDev,0,sector,512)!=512)return 0;
    MbrPartition parts[4];const int count=MbrPartitions(sector,blocks*(blockSize/512),parts);
    if(count<=0)return 0;
    uint32_t registered=0;
    for(int i=0;i<count && s_partPoolNext<PART_POOL_SIZE;++i) {
        const uint32_t slot=s_partPoolNext++;
        auto& pp=s_partPool[slot];pp.parent=parentDev;pp.startByte=parts[i].first*512;pp.lengthBytes=parts[i].count*512;
        unsigned n=0;while(parentDev->name[n] && n<10){pp.name[n]=parentDev->name[n];++n;}
        pp.name[n++]='p';pp.name[n++]='1'+i;pp.name[n]=0;
        auto& device=s_partDevices[slot];device={reinterpret_cast<const DeviceOps*>(&s_partOps),pp.name,DeviceType::Block,&pp};
        if(DeviceRegister(&device)) {
            ++registered;SerialPrintf("mbr: %s LBA=%lu sectors=%lu\n",pp.name,parts[i].first,parts[i].count);
        }
    }
    return registered;
}

#if defined(BROOK_VOLUME_ENCRYPTION)
bool PartitionVerifiedVolumeIdentity(Device* partition, BootVolumeKeyIdentity& identity)
{
    auto* parent = PartitionParentDevice(partition);
    if (!parent || DeviceBlockSize(parent) != 512 ||
        !PartitionGptIdentity(partition, identity.partitionGuid, &identity.partitionNumber,
                              &identity.firstLba, &identity.sectors)) return false;
    const uint64_t sectors = DeviceBlockCount(parent);
    if (sectors < 68 || sectors > ~uint64_t{0} / 512) return false;
    const auto read = [&](uint64_t lba, uint8_t* bytes, uint32_t count) {
        return parent->ops->read(parent, lba * 512, bytes, count) == int(count);
    };
    alignas(16) uint8_t sector[512];
    StrictGptHeader primary{}, backup{};
    if (!read(0, sector, sizeof sector) || StrictGptProtectiveMbr(sector, sectors) != StrictMbrResult::Protective ||
        !read(1, sector, sizeof sector) ||
        StrictGptCheckHeader(sector, 512, sectors, false, primary) != StrictGptResult::Ok ||
        !read(sectors - 1, sector, sizeof sector) ||
        StrictGptCheckHeader(sector, 512, sectors, true, backup) != StrictGptResult::Ok ||
        primary.count != backup.count || primary.entrySize != backup.entrySize ||
        identity.partitionNumber > primary.count) return false;

    const uint32_t bytes = primary.count * primary.entrySize;
    auto* entries = static_cast<uint8_t*>(kmalloc(2 * bytes));
    if (!entries) return false;
    const auto* entry = entries + (identity.partitionNumber - 1) * primary.entrySize;
    const bool valid = read(primary.entriesLba, entries, bytes) && read(backup.entriesLba, entries + bytes, bytes) &&
                       StrictGptCheckCopies(primary, entries, backup, entries + bytes, bytes) == StrictGptResult::Ok &&
                       !StrictAllZero(entry, 16) &&
                       !BootVolumeEqual(entry, reinterpret_cast<const uint8_t*>(&GPT_TYPE_EFI_SYSTEM), 16) &&
                       BootVolumeEqual(entry + 16, identity.partitionGuid, 16) &&
                       StrictLe64(entry + 32) == identity.firstLba &&
                       StrictLe64(entry + 40) - identity.firstLba + 1 == identity.sectors;
    kfree(entries);
    if (valid) __builtin_memcpy(identity.diskGuid, primary.diskGuid, sizeof identity.diskGuid);
    return valid;
}
#endif

} // namespace brook
