#pragma once
// ntfs_volume.h -- read-only NTFS volume parser (no kernel dependencies).
//
// Read-only by construction: the only I/O capability this parser receives is
// NtfsIo::read. It has no write, flush or journal path, never replays
// $LogFile and never changes the volume dirty flag or any timestamp.
//
// Supported: NTFS 3.x boot sector/BPB, $MFT with update sequence arrays,
// $ATTRIBUTE_LIST (including a fragmented $MFT), resident and non-resident
// attributes, run lists with sparse runs, LZNT1-compressed $DATA,
// $INDEX_ROOT/$INDEX_ALLOCATION ($I30) B+ trees for lookup and readdir,
// Win32/POSIX names as UTF-8 (DOS-only 8.3 names are skipped).
// Refused: BitLocker volumes (mount fails), EFS-encrypted files and reparse
// points (open fails with -EOPNOTSUPP).
//
// Not thread-safe: the caller serializes every call on one volume.
#include <stdint.h>

namespace brook {

// Implemented by the embedding environment (kernel heap or host malloc).
void* NtfsAllocate(uint64_t bytes);
void NtfsFree(void* memory);

struct NtfsIo {
    void* context;
    // Read exactly `bytes` at byte `offset`. Offsets and lengths are always
    // multiples of 512. Returns bytes read or a negative errno.
    int (*read)(void* context, uint64_t offset, void* out, uint64_t bytes);
};

enum class NtfsProbeResult : uint8_t { None, Ntfs, BitLocker };
// Classify a 512-byte boot sector without trusting any other field.
NtfsProbeResult NtfsProbeBootSector(const uint8_t sector[512]);

struct NtfsTime { int64_t sec; int32_t nsec; };
struct NtfsStat {
    uint64_t record;      // MFT record number (inode)
    uint64_t size;        // unnamed $DATA size (0 for directories)
    uint64_t allocated;   // bytes allocated on disk
    uint32_t attributes;  // FILE_ATTRIBUTE_* from $STANDARD_INFORMATION
    uint16_t links;       // non-DOS names
    bool isDir;
    bool reparse;
    bool encrypted;
    bool compressed;
    bool sparse;
    NtfsTime created, modified, changed, accessed;
};

struct NtfsVolumeInfo {
    uint64_t totalClusters;
    uint32_t clusterSize, recordSize, indexBlockSize, sectorSize;
    uint8_t majorVersion, minorVersion;
    uint16_t volumeFlags;  // VOLUME_* from $VOLUME_INFORMATION
    bool dirty;            // VOLUME_IS_DIRTY (logged, never cleared)
    bool hibernated;       // hiberfil.sys present and marked hibernated
    char label[129];       // UTF-8
    uint64_t serial;
};

struct NtfsRun { uint64_t vcn, lcn, length; }; // lcn==NtfsSparse for holes
constexpr uint64_t NtfsSparse = ~uint64_t{0};

// Open attribute stream (unnamed $DATA of a file, or $I30 allocation).
struct NtfsStream {
    uint64_t record = 0;
    bool resident = false;
    bool compressed = false;
    uint8_t* residentData = nullptr;
    uint64_t dataSize = 0, initializedSize = 0, allocatedSize = 0;
    NtfsRun* runs = nullptr;
    uint32_t runCount = 0;
    uint32_t compressionUnitClusters = 0;
    // One decompressed compression unit cache.
    uint8_t* unitBuffer = nullptr;
    uint8_t* unitScratch = nullptr;
    uint64_t cachedUnit = ~uint64_t{0};
};

// Directory enumeration callback: return false to stop.
struct NtfsDirEntry {
    const char* name;      // UTF-8, NUL-terminated
    uint32_t nameBytes;
    uint64_t record;
    uint64_t size;         // from the index key (may lag the file record)
    bool isDir;
};
using NtfsDirCallback = bool (*)(void* context, const NtfsDirEntry& entry);

class NtfsVolume {
public:
    static constexpr uint64_t RootRecord = 5;
    NtfsVolume() = default;
    NtfsVolume(const NtfsVolume&) = delete;
    NtfsVolume& operator=(const NtfsVolume&) = delete;
    ~NtfsVolume() { Unmount(); }

    // Validate and load metadata. deviceBytes bounds every read.
    int Mount(NtfsIo io, uint64_t deviceBytes);
    void Unmount();
    const NtfsVolumeInfo& Info() const { return info_; }

    int Stat(uint64_t record, NtfsStat* out);
    // Exact (case-sensitive) lookup of one UTF-8 component in a directory.
    int Lookup(uint64_t directory, const char* name, uint32_t nameBytes, uint64_t* child);
    // Absolute or relative-to-root path; "" and "/" are the root.
    int LookupPath(const char* path, uint64_t* record);
    // In B+ tree order; DOS-only names and metafiles are skipped.
    int ReadDirectory(uint64_t directory, NtfsDirCallback callback, void* context);
    // Primary (non-DOS) parent and UTF-8 leaf name of a record.
    int ParentOf(uint64_t record, uint64_t* parent, char* leaf, uint32_t capacity);

    // Data streams. OpenData refuses encrypted files and reparse points.
    int OpenData(uint64_t record, NtfsStream* stream);
    // outIsDeviceSafe: `out` may be handed to NtfsIo::read (a kernel buffer).
    // Pass false for caller memory a block driver must never see, such as a
    // user-space address: some drivers translate their destination through
    // the kernel page table for DMA, and a user address resolves through the
    // low identity map to an unrelated physical frame (13 Dec). Sector-aligned
    // runs are then staged through stage_ (1 MiB) and copied out.
    int ReadStream(NtfsStream* stream, uint64_t offset, void* out, uint64_t length,
                   bool outIsDeviceSafe = true);
    void CloseStream(NtfsStream* stream);

    // Count free clusters from $Bitmap (computed once, then cached).
    int FreeClusters(uint64_t* out);

    struct Stats { uint64_t deviceReads, deviceBytes, recordCacheHits, recordReads; };
    Stats GetStats() const { return stats_; }

private:
    int ReadDevice(uint64_t offset, void* out, uint64_t bytes);
    int ReadRecordRaw(uint64_t record, uint8_t* out);
    int LoadRecord(uint64_t record, const uint8_t** out);
    int CollectAttribute(uint64_t record, uint32_t type, const char16_t* name, uint8_t nameLength,
                         NtfsStream* stream, uint16_t* flagsOut);
    int ReadNonResident(NtfsStream* stream, uint64_t offset, uint8_t* out, uint64_t length,
                        bool outIsDeviceSafe = true);
    int ReadCompressed(NtfsStream* stream, uint64_t offset, uint8_t* out, uint64_t length);
    int ReadClusters(const NtfsStream* stream, uint64_t vcn, uint64_t count, uint8_t* out);
    int LoadMftRuns();
    int LoadUpcase();
    int LoadVolumeInfo();
    void DetectHibernation();
    int CompareUpcase(const char16_t* a, uint32_t an, const char16_t* b, uint32_t bn) const;
    int WalkIndex(uint64_t directory, const char16_t* key, uint32_t keyLength,
                  NtfsDirCallback callback, void* context, uint64_t* found);
    int WalkNode(NtfsStream* allocation, const uint8_t* entries, uint32_t bytes, uint32_t depth,
                 const char16_t* key, uint32_t keyLength, void* visitor, uint64_t* found, bool* stop);
    int LoadIndexBlock(NtfsStream* allocation, uint64_t vcn, uint8_t** block, uint32_t depth);

    NtfsIo io_{};
    uint64_t deviceBytes_ = 0;
    NtfsVolumeInfo info_{};
    bool mounted_ = false;
    uint64_t mftLcn_ = 0;
    NtfsRun* mftRuns_ = nullptr;
    uint32_t mftRunCount_ = 0;
    uint64_t mftRecords_ = 0;
    char16_t* upcase_ = nullptr;
    uint32_t upcaseLength_ = 0;
    uint8_t* bounce_ = nullptr;           // device read buffer
    static constexpr uint32_t BounceBytes = 256 * 1024;
    static constexpr uint64_t DirectBytes = 4ull << 20;   // per direct device read
    uint8_t* stage_ = nullptr;            // lazily allocated staging for caller memory
    static constexpr uint64_t StageBytes = 1ull << 20;
    // Direct-mapped MFT record cache.
    static constexpr uint32_t RecordCacheSlots = 64;
    uint8_t* recordCache_ = nullptr;
    uint64_t recordCacheTag_[RecordCacheSlots]{};
    // Index block scratch per tree level.
    static constexpr uint32_t MaxIndexDepth = 24;
    uint8_t* indexBlocks_ = nullptr;
    bool freeKnown_ = false;
    uint64_t freeClusters_ = 0;
    Stats stats_{};
};

// UTF-16LE (possibly unpaired surrogates) to UTF-8 (WTF-8 for lone surrogates).
// Returns bytes written (excluding NUL) or -36 if it does not fit.
int NtfsUtf16ToUtf8(const char16_t* in, uint32_t length, char* out, uint32_t capacity);
// Returns UTF-16 code units, -22 for invalid UTF-8, -36 if too long.
int NtfsUtf8ToUtf16(const char* in, uint32_t length, char16_t* out, uint32_t capacity);
// LZNT1 decompression of one compression unit. Returns output bytes produced
// (the remainder of out is zero-filled by the caller) or -5 on corrupt input.
int NtfsLznt1Decompress(const uint8_t* in, uint64_t inBytes, uint8_t* out, uint64_t outBytes);

} // namespace brook
