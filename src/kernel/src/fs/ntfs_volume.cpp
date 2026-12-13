// ntfs_volume.cpp -- read-only NTFS volume parser. See ntfs_volume.h.
//
// This file must never gain a device write path: it receives only
// NtfsIo::read. test_ntfs_no_write_paths greps the NTFS sources for block
// write entry points.
#include "ntfs_volume.h"

namespace brook {
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "NTFS reader needs little endian");

namespace {
constexpr int EIo = -5, ENoEnt = -2, ENoMem = -12, ENotDir = -20, EIsDir = -21, EInval = -22,
              ENameTooLong = -36, ENotSup = -95, EOverflow = -75;

constexpr uint32_t AttrStandardInformation = 0x10, AttrAttributeList = 0x20, AttrFileName = 0x30,
                   AttrVolumeName = 0x60, AttrVolumeInformation = 0x70, AttrData = 0x80,
                   AttrIndexRoot = 0x90, AttrIndexAllocation = 0xA0, AttrReparsePoint = 0xC0,
                   AttrEnd = 0xFFFFFFFFu;
constexpr uint16_t AttrFlagCompressed = 0x00FF, AttrFlagEncrypted = 0x4000;
constexpr uint32_t FileAttrReparse = 0x400, FileAttrCompressed = 0x800, FileAttrEncrypted = 0x4000,
                   FileAttrSparse = 0x200, FileNameIndexPresent = 0x10000000;
constexpr uint8_t NamespaceDos = 2;
constexpr uint64_t RefMask = 0x0000FFFFFFFFFFFFull;
constexpr char16_t I30[4] = {u'$', u'I', u'3', u'0'};
constexpr uint32_t MaxListBytes = 4u * 1024 * 1024;
constexpr uint32_t MaxRuns = 1u << 24;

inline uint16_t Le16(const uint8_t* p) { uint16_t v; __builtin_memcpy(&v, p, 2); return v; }
inline uint32_t Le32(const uint8_t* p) { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }
inline uint64_t Le64(const uint8_t* p) { uint64_t v; __builtin_memcpy(&v, p, 8); return v; }
inline void Zero(void* p, uint64_t n) { __builtin_memset(p, 0, n); }
inline void Copy(void* d, const void* s, uint64_t n) { __builtin_memcpy(d, s, n); }
inline bool PowerOfTwo(uint64_t v) { return v && !(v & (v - 1)); }
// The kernel has no memcmp; keep this freestanding.
inline bool Same(const void* a, const void* b, uint64_t n) {
    const auto* x = static_cast<const uint8_t*>(a); const auto* y = static_cast<const uint8_t*>(b);
    for (uint64_t i = 0; i < n; ++i) if (x[i] != y[i]) return false;
    return true;
}

// Apply the update sequence array in place. Stride is always 512 bytes.
int Fixup(uint8_t* buffer, uint32_t size, const char magic[4]) {
    if (!Same(buffer, magic, 4)) return EIo;
    const uint32_t offset = Le16(buffer + 4), count = Le16(buffer + 6);
    if (size % 512 || count != size / 512 + 1 || offset < 8 || offset % 2 ||
        offset + uint64_t(count) * 2 > size) return EIo;
    const uint16_t usn = Le16(buffer + offset);
    for (uint32_t i = 1; i < count; ++i) {
        uint8_t* tail = buffer + i * 512 - 2;
        if (Le16(tail) != usn) return EIo;
        Copy(tail, buffer + offset + 2 * i, 2);
    }
    return 0;
}

NtfsTime FromNtTime(uint64_t value) {
    // 100 ns units since 1601-01-01 to Unix seconds/nanoseconds.
    const int64_t unixTicks = int64_t(value) - 116444736000000000LL;
    int64_t sec = unixTicks / 10000000;
    int64_t rem = unixTicks % 10000000;
    if (rem < 0) { rem += 10000000; --sec; }
    return {sec, int32_t(rem * 100)};
}

// Bounded walk over attribute records of one MFT record.
struct AttrCursor {
    const uint8_t* record;
    uint32_t used, offset;
    // Returns 1 with *attr/*length set, 0 at the end marker, <0 on corruption.
    int Next(const uint8_t** attr, uint32_t* length) {
        if (offset + 8 > used) return EIo;
        const uint8_t* a = record + offset;
        const uint32_t type = Le32(a);
        if (type == AttrEnd) return 0;
        if (offset + 16 > used) return EIo;
        const uint32_t len = Le32(a + 4);
        if (len < 24 || len % 8 || len > used - offset) return EIo;
        const bool nonResident = a[8] != 0;
        const uint32_t nameLength = a[9], nameOffset = Le16(a + 10);
        if (nonResident && len < 0x40) return EIo;
        if (nameLength && nameOffset + nameLength * 2u > len) return EIo;
        if (!nonResident) {
            const uint32_t valueLength = Le32(a + 0x10), valueOffset = Le16(a + 0x14);
            if (valueOffset > len || valueLength > len - valueOffset) return EIo;
        } else if (Le16(a + 0x20) >= len) return EIo;
        offset += len;
        *attr = a; *length = len;
        return 1;
    }
};

bool AttrNameIs(const uint8_t* attr, const char16_t* name, uint8_t nameLength) {
    if (attr[9] != nameLength) return false;
    const uint8_t* p = attr + Le16(attr + 10);
    for (uint32_t i = 0; i < nameLength; ++i) if (Le16(p + 2 * i) != uint16_t(name[i])) return false;
    return true;
}

const uint8_t* ResidentValue(const uint8_t* attr, uint32_t* bytes) {
    *bytes = Le32(attr + 0x10);
    return attr + Le16(attr + 0x14);
}

// Growable run array.
struct RunVector {
    NtfsRun* runs = nullptr;
    uint32_t count = 0, capacity = 0;
    bool Push(const NtfsRun& run) {
        if (count && runs[count - 1].lcn != NtfsSparse && run.lcn != NtfsSparse &&
            runs[count - 1].lcn + runs[count - 1].length == run.lcn &&
            runs[count - 1].vcn + runs[count - 1].length == run.vcn) {
            runs[count - 1].length += run.length; return true;
        }
        if (count == capacity) {
            const uint32_t next = capacity ? capacity * 2 : 16;
            if (next > MaxRuns) return false;
            auto* grown = static_cast<NtfsRun*>(NtfsAllocate(uint64_t(next) * sizeof(NtfsRun)));
            if (!grown) return false;
            if (count) Copy(grown, runs, uint64_t(count) * sizeof(NtfsRun));
            NtfsFree(runs);
            runs = grown; capacity = next;
        }
        runs[count++] = run;
        return true;
    }
    void Release() { NtfsFree(runs); runs = nullptr; count = capacity = 0; }
};

// Decode one attribute extent's mapping pairs. LCN deltas restart per extent.
int DecodeRuns(const uint8_t* attr, uint32_t length, uint64_t totalClusters, RunVector& out) {
    const uint64_t lowest = Le64(attr + 0x10), highest = Le64(attr + 0x18);
    uint32_t at = Le16(attr + 0x20);
    uint64_t vcn = lowest;
    int64_t lcn = 0;
    if (out.count) {
        const NtfsRun& last = out.runs[out.count - 1];
        if (last.vcn + last.length != lowest) return EIo;
    } else if (lowest != 0) return EIo;
    while (at < length) {
        const uint8_t header = attr[at++];
        if (!header) break;
        const uint32_t lengthBytes = header & 0x0F, offsetBytes = header >> 4;
        if (!lengthBytes || lengthBytes > 8 || offsetBytes > 8 || at + lengthBytes + offsetBytes > length)
            return EIo;
        uint64_t runLength = 0;
        for (uint32_t i = 0; i < lengthBytes; ++i) runLength |= uint64_t(attr[at + i]) << (8 * i);
        at += lengthBytes;
        if (!runLength || runLength > (uint64_t(1) << 48)) return EIo;
        NtfsRun run{vcn, NtfsSparse, runLength};
        if (offsetBytes) {
            uint64_t raw = 0;
            for (uint32_t i = 0; i < offsetBytes; ++i) raw |= uint64_t(attr[at + i]) << (8 * i);
            if (offsetBytes < 8 && (attr[at + offsetBytes - 1] & 0x80)) raw |= ~uint64_t(0) << (8 * offsetBytes);
            lcn += int64_t(raw);
            if (lcn < 0 || uint64_t(lcn) > totalClusters || runLength > totalClusters - uint64_t(lcn)) return EIo;
            run.lcn = uint64_t(lcn);
        }
        at += offsetBytes;
        if (!out.Push(run)) return ENoMem;
        vcn += runLength;
    }
    // An empty extent has highest == lowest - 1 (i.e. ~0 for an empty stream).
    if (vcn != highest + 1 && vcn != lowest) return EIo;
    return 0;
}

const NtfsRun* FindRun(const NtfsRun* runs, uint32_t count, uint64_t vcn) {
    uint32_t low = 0, high = count;
    while (low < high) {
        const uint32_t mid = low + (high - low) / 2;
        if (runs[mid].vcn + runs[mid].length <= vcn) low = mid + 1;
        else high = mid;
    }
    return low < count && runs[low].vcn <= vcn ? &runs[low] : nullptr;
}

char16_t AsciiUpper(char16_t c) { return c >= u'a' && c <= u'z' ? char16_t(c - 32) : c; }

} // namespace

NtfsProbeResult NtfsProbeBootSector(const uint8_t sector[512]) {
    if (sector[510] != 0x55 || sector[511] != 0xAA) return NtfsProbeResult::None;
    if (Same(sector + 3, "-FVE-FS-", 8)) return NtfsProbeResult::BitLocker;
    if (Same(sector + 3, "NTFS    ", 8)) return NtfsProbeResult::Ntfs;
    return NtfsProbeResult::None;
}

int NtfsUtf16ToUtf8(const char16_t* in, uint32_t length, char* out, uint32_t capacity) {
    uint32_t at = 0;
    for (uint32_t i = 0; i < length; ++i) {
        uint32_t c = in[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < length && in[i + 1] >= 0xDC00 && in[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (in[i + 1] - 0xDC00);
            ++i;
        }
        uint8_t bytes[4]; uint32_t n;
        if (c < 0x80) { bytes[0] = uint8_t(c); n = 1; }
        else if (c < 0x800) { bytes[0] = uint8_t(0xC0 | (c >> 6)); bytes[1] = uint8_t(0x80 | (c & 63)); n = 2; }
        else if (c < 0x10000) {
            bytes[0] = uint8_t(0xE0 | (c >> 12)); bytes[1] = uint8_t(0x80 | ((c >> 6) & 63));
            bytes[2] = uint8_t(0x80 | (c & 63)); n = 3;
        } else {
            bytes[0] = uint8_t(0xF0 | (c >> 18)); bytes[1] = uint8_t(0x80 | ((c >> 12) & 63));
            bytes[2] = uint8_t(0x80 | ((c >> 6) & 63)); bytes[3] = uint8_t(0x80 | (c & 63)); n = 4;
        }
        if (at + n + 1 > capacity) return ENameTooLong;
        for (uint32_t k = 0; k < n; ++k) out[at++] = char(bytes[k]);
    }
    if (at + 1 > capacity) return ENameTooLong;
    out[at] = 0;
    return int(at);
}

int NtfsUtf8ToUtf16(const char* text, uint32_t length, char16_t* out, uint32_t capacity) {
    const auto* in = reinterpret_cast<const uint8_t*>(text);
    uint32_t at = 0;
    for (uint32_t i = 0; i < length;) {
        uint32_t c = in[i], n;
        if (c < 0x80) n = 1;
        else if ((c & 0xE0) == 0xC0) { c &= 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { c &= 0x0F; n = 3; }
        else if ((c & 0xF8) == 0xF0) { c &= 0x07; n = 4; }
        else return EInval;
        if (i + n > length) return EInval;
        for (uint32_t k = 1; k < n; ++k) {
            if ((in[i + k] & 0xC0) != 0x80) return EInval;
            c = (c << 6) | (in[i + k] & 63);
        }
        if ((n == 2 && c < 0x80) || (n == 3 && c < 0x800) || (n == 4 && (c < 0x10000 || c > 0x10FFFF)))
            return EInval;
        i += n;
        if (c >= 0x10000) {
            if (at + 2 > capacity) return ENameTooLong;
            c -= 0x10000;
            out[at++] = char16_t(0xD800 + (c >> 10));
            out[at++] = char16_t(0xDC00 + (c & 0x3FF));
        } else {
            if (at + 1 > capacity) return ENameTooLong;
            out[at++] = char16_t(c);
        }
    }
    return int(at);
}

int NtfsLznt1Decompress(const uint8_t* in, uint64_t inBytes, uint8_t* out, uint64_t outBytes) {
    uint64_t ip = 0, op = 0;
    while (ip + 2 <= inBytes && op < outBytes) {
        const uint16_t header = Le16(in + ip);
        ip += 2;
        if (!header) break;
        const uint64_t chunkBytes = uint64_t(header & 0x0FFF) + 1;
        if (chunkBytes > inBytes - ip) return EIo;
        const uint64_t chunkEnd = ip + chunkBytes;
        const uint64_t chunkStart = op;
        const uint64_t chunkLimit = outBytes - op < 4096 ? outBytes - op : 4096;
        if (!(header & 0x8000)) {
            if (chunkBytes > chunkLimit) return EIo;
            Copy(out + op, in + ip, chunkBytes);
            op += chunkBytes;
            ip = chunkEnd;
        } else {
            while (ip < chunkEnd) {
                const uint8_t flags = in[ip++];
                for (uint32_t bit = 0; bit < 8 && ip < chunkEnd; ++bit) {
                    if (!(flags & (1u << bit))) {
                        if (op - chunkStart >= chunkLimit) return EIo;
                        out[op++] = in[ip++];
                        continue;
                    }
                    if (ip + 2 > chunkEnd) return EIo;
                    const uint16_t token = Le16(in + ip);
                    ip += 2;
                    const uint64_t position = op - chunkStart;
                    if (!position) return EIo;
                    uint32_t lengthBits = 12;
                    for (uint64_t p = position - 1; p >= 0x10; p >>= 1) --lengthBits;
                    const uint64_t back = (uint64_t(token) >> lengthBits) + 1;
                    const uint64_t count = (token & ((1u << lengthBits) - 1)) + 3;
                    if (back > position || count > chunkLimit - position) return EIo;
                    for (uint64_t k = 0; k < count; ++k, ++op) out[op] = out[op - back];
                }
            }
        }
        // Every chunk stands for 4 KiB of output; a short compressed chunk is
        // zero padded (as in ntfs-3g's ntfs_decompress).
        const uint64_t produced = op - chunkStart;
        if (produced < chunkLimit) {
            Zero(out + op, chunkLimit - produced);
            op += chunkLimit - produced;
        }
    }
    return int(op);
}

// ---------------------------------------------------------------- device I/O

int NtfsVolume::ReadDevice(uint64_t offset, void* out, uint64_t bytes) {
    if (!bytes) return 0;
    if (offset % 512 || bytes % 512 || offset > deviceBytes_ || bytes > deviceBytes_ - offset) return EIo;
    ++stats_.deviceReads; stats_.deviceBytes += bytes;
    const int result = io_.read(io_.context, offset, out, bytes);
    if (result < 0) return result;
    return uint64_t(result) == bytes ? 0 : EIo;
}

// Read whole clusters [vcn, vcn+count) of a non-resident stream; holes read as zero.
int NtfsVolume::ReadClusters(const NtfsStream* stream, uint64_t vcn, uint64_t count, uint8_t* out) {
    const uint64_t cs = info_.clusterSize;
    while (count) {
        const NtfsRun* run = FindRun(stream->runs, stream->runCount, vcn);
        if (!run) return EIo;
        uint64_t n = run->vcn + run->length - vcn;
        if (n > count) n = count;
        if (run->lcn == NtfsSparse) Zero(out, n * cs);
        else if (int e = ReadDevice((run->lcn + (vcn - run->vcn)) * cs, out, n * cs)) return e;
        out += n * cs; vcn += n; count -= n;
    }
    return 0;
}

// Bytes [offset, offset+length) of a non-resident uncompressed stream. Zero
// beyond initialized size. offset+length <= dataSize. Sector-aligned runs go
// straight to `out` only when outIsDeviceSafe; otherwise through stage_ or the
// bounce buffer, so a block driver never receives caller (user) memory.
int NtfsVolume::ReadNonResident(NtfsStream* stream, uint64_t offset, uint8_t* out, uint64_t length,
                                bool outIsDeviceSafe) {
    const uint64_t cs = info_.clusterSize;
    const uint64_t end = offset + length;
    uint64_t pos = offset;
    while (pos < end) {
        if (pos >= stream->initializedSize) { Zero(out + (pos - offset), end - pos); break; }
        const uint64_t limit = end < stream->initializedSize ? end : stream->initializedSize;
        const uint64_t vcn = pos / cs, within = pos % cs;
        const NtfsRun* run = FindRun(stream->runs, stream->runCount, vcn);
        if (!run) return EIo;
        uint64_t n = (run->vcn + run->length - vcn) * cs - within;
        if (n > limit - pos) n = limit - pos;
        if (run->lcn == NtfsSparse) {
            if (n > DirectBytes) n = DirectBytes;
            Zero(out + (pos - offset), n);
        } else {
            const uint64_t device = (run->lcn + (vcn - run->vcn)) * cs + within;
            const uint64_t aligned = device & ~uint64_t(511), head = device - aligned;
            if (!head && n >= 512 && outIsDeviceSafe) {
                // Sector-aligned run: read straight into the caller's buffer,
                // up to DirectBytes per device request (large sequential copies).
                n &= ~uint64_t(511);
                if (n > DirectBytes) n = DirectBytes;
                if (int e = ReadDevice(device, out + (pos - offset), n)) return e;
            } else if (!head && n >= 512 && stage_) {
                // Caller memory the device must not see: stage, then copy.
                n &= ~uint64_t(511);
                if (n > StageBytes) n = StageBytes;
                if (int e = ReadDevice(device, stage_, n)) return e;
                Copy(out + (pos - offset), stage_, n);
            } else {
                if (n > BounceBytes - 512) n = BounceBytes - 512;
                const uint64_t span = (head + n + 511) & ~uint64_t(511);
                if (int e = ReadDevice(aligned, bounce_, span)) return e;
                Copy(out + (pos - offset), bounce_ + head, n);
            }
        }
        pos += n;
    }
    return 0;
}

int NtfsVolume::ReadCompressed(NtfsStream* stream, uint64_t offset, uint8_t* out, uint64_t length) {
    const uint64_t cs = info_.clusterSize, unitClusters = stream->compressionUnitClusters;
    const uint64_t unitBytes = unitClusters * cs;
    uint64_t pos = offset;
    const uint64_t end = offset + length;
    while (pos < end) {
        const uint64_t unit = pos / unitBytes;
        if (stream->cachedUnit != unit) {
            stream->cachedUnit = ~uint64_t{0};
            const uint64_t first = unit * unitClusters;
            uint64_t allocated = 0;
            bool holeSeen = false;
            for (uint64_t vcn = first; vcn < first + unitClusters;) {
                const NtfsRun* run = FindRun(stream->runs, stream->runCount, vcn);
                uint64_t n = run ? run->vcn + run->length - vcn : first + unitClusters - vcn;
                if (n > first + unitClusters - vcn) n = first + unitClusters - vcn;
                if (!run || run->lcn == NtfsSparse) holeSeen = true;
                else if (holeSeen) return EIo; // data after a hole inside one unit
                else allocated += n;
                vcn += n;
            }
            if (allocated == unitClusters) {
                if (int e = ReadClusters(stream, first, unitClusters, stream->unitBuffer)) return e;
            } else if (!allocated) {
                Zero(stream->unitBuffer, unitBytes);
            } else {
                if (int e = ReadClusters(stream, first, allocated, stream->unitScratch)) return e;
                const int produced = NtfsLznt1Decompress(stream->unitScratch, allocated * cs,
                                                         stream->unitBuffer, unitBytes);
                if (produced < 0) return produced;
                if (uint64_t(produced) < unitBytes) Zero(stream->unitBuffer + produced, unitBytes - produced);
            }
            stream->cachedUnit = unit;
        }
        const uint64_t within = pos - unit * unitBytes;
        uint64_t n = unitBytes - within;
        if (n > end - pos) n = end - pos;
        Copy(out + (pos - offset), stream->unitBuffer + within, n);
        pos += n;
    }
    // Bytes past the initialized size read as zero.
    if (end > stream->initializedSize) {
        const uint64_t from = offset > stream->initializedSize ? offset : stream->initializedSize;
        Zero(out + (from - offset), end - from);
    }
    return 0;
}

// ---------------------------------------------------------------- MFT records

int NtfsVolume::ReadRecordRaw(uint64_t record, uint8_t* out) {
    const uint64_t rs = info_.recordSize, cs = info_.clusterSize;
    if (mftRecords_ && record >= mftRecords_) return ENoEnt;
    if (record > (~uint64_t{0} / rs)) return EOverflow;
    uint64_t pos = record * rs, done = 0;
    while (done < rs) {
        const uint64_t vcn = pos / cs, within = pos % cs;
        const NtfsRun* run = FindRun(mftRuns_, mftRunCount_, vcn);
        if (!run || run->lcn == NtfsSparse) return EIo;
        uint64_t n = (run->vcn + run->length - vcn) * cs - within;
        if (n > rs - done) n = rs - done;
        if (int e = ReadDevice((run->lcn + (vcn - run->vcn)) * cs + within, out + done, n)) return e;
        done += n; pos += n;
    }
    ++stats_.recordReads;
    if (int e = Fixup(out, uint32_t(rs), "FILE")) return e;
    const uint32_t firstAttr = Le16(out + 0x14), used = Le32(out + 0x18);
    if (used > rs || used < 0x30 || firstAttr < 0x30 || firstAttr >= used || firstAttr % 8) return EIo;
    return 0;
}

int NtfsVolume::LoadRecord(uint64_t record, const uint8_t** out) {
    const uint32_t slot = uint32_t(record % RecordCacheSlots);
    uint8_t* buffer = recordCache_ + uint64_t(slot) * info_.recordSize;
    if (recordCacheTag_[slot] == record + 1) { ++stats_.recordCacheHits; *out = buffer; return 0; }
    recordCacheTag_[slot] = 0;
    if (int e = ReadRecordRaw(record, buffer)) return e;
    recordCacheTag_[slot] = record + 1;
    *out = buffer;
    return 0;
}

// Locate the attribute (type, name) of a file, following $ATTRIBUTE_LIST.
// Resident values are copied into stream->residentData; non-resident run lists
// are merged in VCN order. sizesOnly skips the run list.
int NtfsVolume::CollectAttribute(uint64_t record, uint32_t type, const char16_t* name, uint8_t nameLength,
                                 NtfsStream* stream, uint16_t* flagsOut) {
    *stream = {};
    stream->record = record;
    const uint32_t rs = info_.recordSize;
    auto* base = static_cast<uint8_t*>(NtfsAllocate(rs));
    auto* extent = static_cast<uint8_t*>(NtfsAllocate(rs));
    uint8_t* list = nullptr;
    RunVector runs;
    int error = 0;
    bool found = false, haveList = false;
    uint32_t listBytes = 0;
    auto finish = [&](int e) {
        NtfsFree(base); NtfsFree(extent); NtfsFree(list);
        if (e) { runs.Release(); NtfsFree(stream->residentData); *stream = {}; }
        else { stream->runs = runs.runs; stream->runCount = runs.count; }
        return e;
    };
    if (!base || !extent) return finish(ENoMem);
    {
        const uint8_t* cached = nullptr;
        if ((error = LoadRecord(record, &cached))) return finish(error);
        Copy(base, cached, rs);
    }
    if (!(Le16(base + 0x16) & 1)) return finish(ENoEnt);
    // Take one attribute extent into the stream. first: lowest VCN is 0.
    auto take = [&](const uint8_t* attr, uint32_t length) -> int {
        const bool nonResident = attr[8] != 0;
        const uint16_t flags = Le16(attr + 0x0C);
        if (!nonResident) {
            if (found) return EIo;
            uint32_t bytes; const uint8_t* value = ResidentValue(attr, &bytes);
            stream->resident = true;
            stream->residentData = static_cast<uint8_t*>(NtfsAllocate(bytes ? bytes : 1));
            if (!stream->residentData) return ENoMem;
            Copy(stream->residentData, value, bytes);
            stream->dataSize = stream->initializedSize = stream->allocatedSize = bytes;
            if (flagsOut) *flagsOut = flags;
            found = true;
            return 0;
        }
        if (found && stream->resident) return EIo;
        if (Le64(attr + 0x10) == 0) {
            stream->allocatedSize = Le64(attr + 0x28);
            stream->dataSize = Le64(attr + 0x30);
            stream->initializedSize = Le64(attr + 0x38);
            if (stream->dataSize > stream->allocatedSize || stream->initializedSize > stream->dataSize) return EIo;
            const uint8_t unit = attr[0x22];
            stream->compressed = (flags & AttrFlagCompressed) != 0;
            if (stream->compressed) {
                if (!unit || unit > 8) return ENotSup;
                stream->compressionUnitClusters = 1u << unit;
            }
            if (flagsOut) *flagsOut = flags;
        } else if (!found) return EIo; // first extent must start at VCN 0
        found = true;
        return DecodeRuns(attr, length, info_.totalClusters, runs);
    };
    AttrCursor cursor{base, Le32(base + 0x18), Le16(base + 0x14)};
    const uint8_t* attr; uint32_t length; int step;
    const uint8_t* listAttr = nullptr; uint32_t listAttrLength = 0;
    while ((step = cursor.Next(&attr, &length)) > 0) {
        if (Le32(attr) == AttrAttributeList) { listAttr = attr; listAttrLength = length; haveList = true; }
    }
    if (step < 0) return finish(step);
    if (!haveList) {
        cursor = {base, Le32(base + 0x18), Le16(base + 0x14)};
        while ((step = cursor.Next(&attr, &length)) > 0) {
            if (Le32(attr) != type || !AttrNameIs(attr, name, nameLength)) continue;
            if ((error = take(attr, length))) return finish(error);
            if (stream->resident) break;
        }
        if (step < 0) return finish(step);
        return finish(found ? 0 : ENoEnt);
    }
    // Copy the attribute list value.
    if (!listAttr[8]) {
        const uint8_t* value = ResidentValue(listAttr, &listBytes);
        list = static_cast<uint8_t*>(NtfsAllocate(listBytes ? listBytes : 1));
        if (!list) return finish(ENoMem);
        Copy(list, value, listBytes);
    } else {
        RunVector listRuns;
        NtfsStream listStream{};
        listStream.dataSize = Le64(listAttr + 0x30);
        listStream.initializedSize = Le64(listAttr + 0x38);
        if (listStream.dataSize > MaxListBytes || listStream.initializedSize > listStream.dataSize)
            return finish(EIo);
        if ((error = DecodeRuns(listAttr, listAttrLength, info_.totalClusters, listRuns))) {
            listRuns.Release(); return finish(error);
        }
        listStream.runs = listRuns.runs; listStream.runCount = listRuns.count;
        listBytes = uint32_t(listStream.dataSize);
        list = static_cast<uint8_t*>(NtfsAllocate(listBytes ? listBytes : 1));
        error = list ? ReadNonResident(&listStream, 0, list, listBytes) : ENoMem;
        listRuns.Release();
        if (error) return finish(error);
    }
    // Entries are sorted by type, name and lowest VCN.
    for (uint32_t at = 0; at + 0x1A <= listBytes;) {
        const uint8_t* entry = list + at;
        const uint32_t entryLength = Le16(entry + 4);
        if (entryLength < 0x1A || entryLength % 8 || entryLength > listBytes - at) return finish(EIo);
        at += entryLength;
        if (Le32(entry) != type) continue;
        const uint8_t entryNameLength = entry[6], entryNameOffset = entry[7];
        if (entryNameOffset + entryNameLength * 2u > entryLength) return finish(EIo);
        bool nameMatch = entryNameLength == nameLength;
        for (uint32_t i = 0; nameMatch && i < nameLength; ++i)
            nameMatch = Le16(entry + entryNameOffset + 2 * i) == uint16_t(name[i]);
        if (!nameMatch) continue;
        const uint64_t lowestVcn = Le64(entry + 8), reference = Le64(entry + 0x10) & RefMask;
        const uint8_t* holder = base;
        if (reference != record) {
            if ((error = ReadRecordRaw(reference, extent))) return finish(error);
            if ((Le64(extent + 0x20) & RefMask) != record || !(Le16(extent + 0x16) & 1)) return finish(EIo);
            holder = extent;
        }
        AttrCursor inner{holder, Le32(holder + 0x18), Le16(holder + 0x14)};
        bool located = false;
        while ((step = inner.Next(&attr, &length)) > 0) {
            if (Le32(attr) != type || !AttrNameIs(attr, name, nameLength)) continue;
            if (attr[8] ? Le64(attr + 0x10) != lowestVcn : lowestVcn != 0) continue;
            if ((error = take(attr, length))) return finish(error);
            located = true;
            break;
        }
        if (step < 0) return finish(step);
        if (!located) return finish(EIo);
        if (stream->resident) break;
    }
    return finish(found ? 0 : ENoEnt);
}

// ---------------------------------------------------------------- mount

int NtfsVolume::LoadMftRuns() {
    const uint32_t rs = info_.recordSize;
    auto* record = static_cast<uint8_t*>(NtfsAllocate(rs));
    if (!record) return ENoMem;
    RunVector runs;
    int error = ReadDevice(mftLcn_ * info_.clusterSize, record, rs);
    if (!error) error = Fixup(record, rs, "FILE");
    bool hasList = false;
    if (!error) {
        AttrCursor cursor{record, Le32(record + 0x18), Le16(record + 0x14)};
        if (cursor.used > rs || cursor.offset >= cursor.used) error = EIo;
        const uint8_t* attr; uint32_t length; int step = 0;
        bool found = false;
        while (!error && (step = cursor.Next(&attr, &length)) > 0) {
            if (Le32(attr) == AttrAttributeList) hasList = true;
            if (Le32(attr) != AttrData || attr[9] || found) continue;
            if (!attr[8] || Le64(attr + 0x10) != 0) { error = EIo; break; }
            mftRecords_ = Le64(attr + 0x30) / rs;
            error = DecodeRuns(attr, length, info_.totalClusters, runs);
            found = true;
        }
        if (!error && step < 0) error = step;
        if (!error && (!found || !runs.count || runs.runs[0].lcn != mftLcn_ || mftRecords_ < 16)) error = EIo;
    }
    NtfsFree(record);
    if (error) { runs.Release(); return error; }
    mftRuns_ = runs.runs; mftRunCount_ = runs.count;
    if (!hasList) return 0;
    // Fragmented $MFT: the extents of record 0 are reachable through the runs
    // already known (NTFS keeps them in the first extent).
    NtfsStream full{};
    error = CollectAttribute(0, AttrData, nullptr, 0, &full, nullptr);
    if (error) return error;
    if (full.resident || !full.runCount) { CloseStream(&full); return EIo; }
    NtfsFree(mftRuns_);
    mftRuns_ = full.runs; mftRunCount_ = full.runCount;
    mftRecords_ = full.dataSize / rs;
    full.runs = nullptr;
    CloseStream(&full);
    for (auto& tag : recordCacheTag_) tag = 0;
    return 0;
}

int NtfsVolume::LoadUpcase() {
    upcaseLength_ = 65536;
    upcase_ = static_cast<char16_t*>(NtfsAllocate(uint64_t(upcaseLength_) * 2));
    if (!upcase_) return ENoMem;
    for (uint32_t i = 0; i < upcaseLength_; ++i) upcase_[i] = AsciiUpper(char16_t(i));
    NtfsStream stream{};
    if (CollectAttribute(10, AttrData, nullptr, 0, &stream, nullptr) == 0) {
        if (stream.dataSize >= 131072 && !stream.compressed) {
            if (ReadStream(&stream, 0, upcase_, 131072) != 131072)
                for (uint32_t i = 0; i < upcaseLength_; ++i) upcase_[i] = AsciiUpper(char16_t(i));
        }
        CloseStream(&stream);
    }
    return 0;
}

int NtfsVolume::LoadVolumeInfo() {
    NtfsStream stream{};
    if (CollectAttribute(3, AttrVolumeInformation, nullptr, 0, &stream, nullptr) == 0) {
        if (stream.resident && stream.dataSize >= 12) {
            info_.majorVersion = stream.residentData[8];
            info_.minorVersion = stream.residentData[9];
            info_.volumeFlags = Le16(stream.residentData + 10);
            info_.dirty = (info_.volumeFlags & 1) != 0;
        }
        CloseStream(&stream);
    } else return EIo;
    if (CollectAttribute(3, AttrVolumeName, nullptr, 0, &stream, nullptr) == 0) {
        if (stream.resident && stream.dataSize <= 256) {
            char16_t name[128];
            Copy(name, stream.residentData, stream.dataSize);
            if (NtfsUtf16ToUtf8(name, uint32_t(stream.dataSize / 2), info_.label, sizeof(info_.label)) < 0)
                info_.label[0] = 0;
        }
        CloseStream(&stream);
    }
    if (info_.majorVersion < 3) return ENotSup;
    return 0;
}

void NtfsVolume::DetectHibernation() {
    uint64_t record;
    if (Lookup(RootRecord, "hiberfil.sys", 12, &record) != 0) return;
    NtfsStream stream{};
    if (OpenData(record, &stream) != 0) return;
    uint8_t head[4];
    if (stream.dataSize >= 4 && ReadStream(&stream, 0, head, 4) == 4) {
        const bool hibr = (head[0] | 0x20) == 'h' && (head[1] | 0x20) == 'i' &&
                          (head[2] | 0x20) == 'b' && (head[3] | 0x20) == 'r';
        info_.hibernated = hibr;
    }
    CloseStream(&stream);
}

int NtfsVolume::Mount(NtfsIo io, uint64_t deviceBytes) {
    Unmount();
    io_ = io;
    deviceBytes_ = deviceBytes;
    info_ = {};
    bounce_ = static_cast<uint8_t*>(NtfsAllocate(BounceBytes));
    if (!bounce_) return ENoMem;
    int error = ReadDevice(0, bounce_, 512);
    if (error) { Unmount(); return error; }
    const uint8_t* boot = bounce_;
    const NtfsProbeResult kind = NtfsProbeBootSector(boot);
    if (kind != NtfsProbeResult::Ntfs) { Unmount(); return kind == NtfsProbeResult::BitLocker ? ENotSup : EInval; }
    const uint32_t bps = Le16(boot + 0x0B);
    const uint8_t rawSpc = boot[0x0D];
    const uint32_t spc = rawSpc > 0x80 ? (256u - rawSpc < 32 ? 1u << (256u - rawSpc) : 0u) : rawSpc;
    const uint64_t totalSectors = Le64(boot + 0x28);
    if (bps < 512 || bps > 4096 || !PowerOfTwo(bps) || !spc || !PowerOfTwo(spc) ||
        uint64_t(bps) * spc > 2u * 1024 * 1024 || !totalSectors) { Unmount(); return EInval; }
    info_.sectorSize = bps;
    info_.clusterSize = bps * spc;
    if (totalSectors > deviceBytes / bps) { Unmount(); return EInval; }
    info_.totalClusters = totalSectors / spc;
    auto sizeOf = [&](int8_t raw) -> uint32_t {
        if (raw > 0) return uint64_t(raw) * info_.clusterSize <= 65536 ? uint32_t(raw) * info_.clusterSize : 0;
        if (raw < -9 && raw >= -16) return 1u << (-raw);
        return 0;
    };
    info_.recordSize = sizeOf(int8_t(boot[0x40]));
    info_.indexBlockSize = sizeOf(int8_t(boot[0x44]));
    mftLcn_ = Le64(boot + 0x30);
    info_.serial = Le64(boot + 0x48);
    if (info_.recordSize < 1024 || !PowerOfTwo(info_.recordSize) || info_.recordSize > 65536 ||
        info_.indexBlockSize < 512 || !PowerOfTwo(info_.indexBlockSize) || info_.indexBlockSize > 65536 ||
        mftLcn_ >= info_.totalClusters) { Unmount(); return EInval; }
    recordCache_ = static_cast<uint8_t*>(NtfsAllocate(uint64_t(RecordCacheSlots) * info_.recordSize));
    indexBlocks_ = static_cast<uint8_t*>(NtfsAllocate(uint64_t(MaxIndexDepth) * info_.indexBlockSize));
    if (!recordCache_ || !indexBlocks_) { Unmount(); return ENoMem; }
    for (auto& tag : recordCacheTag_) tag = 0;
    if ((error = LoadMftRuns()) || (error = LoadVolumeInfo()) || (error = LoadUpcase())) { Unmount(); return error; }
    // The root must be an in-use directory record.
    const uint8_t* root;
    if ((error = LoadRecord(RootRecord, &root)) || !(Le16(root + 0x16) & 2)) { Unmount(); return error ? error : EIo; }
    mounted_ = true;
    DetectHibernation();
    return 0;
}

void NtfsVolume::Unmount() {
    NtfsFree(bounce_); bounce_ = nullptr;
    NtfsFree(stage_); stage_ = nullptr;
    NtfsFree(recordCache_); recordCache_ = nullptr;
    NtfsFree(indexBlocks_); indexBlocks_ = nullptr;
    NtfsFree(mftRuns_); mftRuns_ = nullptr; mftRunCount_ = 0; mftRecords_ = 0;
    NtfsFree(upcase_); upcase_ = nullptr;
    mounted_ = false; freeKnown_ = false;
}

// ---------------------------------------------------------------- files

int NtfsVolume::Stat(uint64_t record, NtfsStat* out) {
    *out = {};
    const uint8_t* cached;
    if (int e = LoadRecord(record, &cached)) return e;
    if (!(Le16(cached + 0x16) & 1) || (Le64(cached + 0x20) & RefMask)) return ENoEnt;
    out->record = record;
    out->isDir = (Le16(cached + 0x16) & 2) != 0;
    bool haveInfo = false;
    uint16_t names = 0;
    AttrCursor cursor{cached, Le32(cached + 0x18), Le16(cached + 0x14)};
    const uint8_t* attr; uint32_t length; int step;
    while ((step = cursor.Next(&attr, &length)) > 0) {
        const uint32_t type = Le32(attr);
        if (type == AttrStandardInformation && !attr[8]) {
            uint32_t bytes; const uint8_t* v = ResidentValue(attr, &bytes);
            if (bytes < 0x24) return EIo;
            out->created = FromNtTime(Le64(v));
            out->modified = FromNtTime(Le64(v + 8));
            out->changed = FromNtTime(Le64(v + 0x10));
            out->accessed = FromNtTime(Le64(v + 0x18));
            out->attributes = Le32(v + 0x20);
            haveInfo = true;
        } else if (type == AttrFileName && !attr[8]) {
            uint32_t bytes; const uint8_t* v = ResidentValue(attr, &bytes);
            if (bytes >= 0x42 && v[0x41] != NamespaceDos) ++names;
        } else if (type == AttrReparsePoint) out->reparse = true;
    }
    if (step < 0) return step;
    if (!haveInfo) return EIo;
    out->links = names ? names : 1;
    out->reparse = out->reparse || (out->attributes & FileAttrReparse);
    out->encrypted = (out->attributes & FileAttrEncrypted) != 0;
    out->compressed = (out->attributes & FileAttrCompressed) != 0;
    out->sparse = (out->attributes & FileAttrSparse) != 0;
    if (!out->isDir) {
        NtfsStream stream{};
        uint16_t flags = 0;
        const int e = CollectAttribute(record, AttrData, nullptr, 0, &stream, &flags);
        if (e == 0) {
            out->size = stream.dataSize;
            out->allocated = stream.allocatedSize;
            if (flags & AttrFlagEncrypted) out->encrypted = true;
            if (flags & AttrFlagCompressed) out->compressed = true;
            CloseStream(&stream);
        } else if (e != ENoEnt && e != ENotSup) return e;
    }
    return 0;
}

int NtfsVolume::OpenData(uint64_t record, NtfsStream* stream) {
    *stream = {};
    NtfsStat st;
    if (int e = Stat(record, &st)) return e;
    if (st.isDir) return EIsDir;
    if (st.encrypted || st.reparse) return ENotSup;
    uint16_t flags = 0;
    int e = CollectAttribute(record, AttrData, nullptr, 0, stream, &flags);
    if (e == ENoEnt) { *stream = {}; stream->record = record; stream->resident = true; return 0; }
    if (e) return e;
    if (flags & AttrFlagEncrypted) { CloseStream(stream); return ENotSup; }
    if (stream->compressed) {
        const uint64_t unitBytes = uint64_t(stream->compressionUnitClusters) * info_.clusterSize;
        if (info_.clusterSize > 4096 || unitBytes > 1024 * 1024) { CloseStream(stream); return ENotSup; }
        stream->unitBuffer = static_cast<uint8_t*>(NtfsAllocate(unitBytes));
        stream->unitScratch = static_cast<uint8_t*>(NtfsAllocate(unitBytes));
        if (!stream->unitBuffer || !stream->unitScratch) { CloseStream(stream); return ENoMem; }
    }
    return 0;
}

int NtfsVolume::ReadStream(NtfsStream* stream, uint64_t offset, void* out, uint64_t length,
                           bool outIsDeviceSafe) {
    if (offset >= stream->dataSize || !length) return 0;
    if (length > stream->dataSize - offset) length = stream->dataSize - offset;
    if (length > 0x7FFFFFFF) length = 0x7FFFFFFF;
    auto* bytes = static_cast<uint8_t*>(out);
    if (stream->resident) { Copy(bytes, stream->residentData + offset, length); return int(length); }
    // Large staged reads keep 1 MiB device requests; without the buffer they
    // fall back to the 256 KiB bounce path (still never into `out`).
    if (!outIsDeviceSafe && !stream->compressed && !stage_ && length >= BounceBytes)
        stage_ = static_cast<uint8_t*>(NtfsAllocate(StageBytes));
    const int e = stream->compressed ? ReadCompressed(stream, offset, bytes, length)
                                     : ReadNonResident(stream, offset, bytes, length, outIsDeviceSafe);
    return e ? e : int(length);
}

void NtfsVolume::CloseStream(NtfsStream* stream) {
    NtfsFree(stream->residentData);
    NtfsFree(stream->runs);
    NtfsFree(stream->unitBuffer);
    NtfsFree(stream->unitScratch);
    *stream = {};
}

int NtfsVolume::ParentOf(uint64_t record, uint64_t* parent, char* leaf, uint32_t capacity) {
    if (record == RootRecord) { *parent = RootRecord; if (capacity) leaf[0] = 0; return 0; }
    const uint8_t* cached;
    if (int e = LoadRecord(record, &cached)) return e;
    AttrCursor cursor{cached, Le32(cached + 0x18), Le16(cached + 0x14)};
    const uint8_t* attr; uint32_t length; int step;
    while ((step = cursor.Next(&attr, &length)) > 0) {
        if (Le32(attr) != AttrFileName || attr[8]) continue;
        uint32_t bytes; const uint8_t* v = ResidentValue(attr, &bytes);
        if (bytes < 0x42 || v[0x41] == NamespaceDos) continue;
        const uint32_t nameLength = v[0x40];
        if (0x42 + nameLength * 2 > bytes) return EIo;
        char16_t name[255];
        Copy(name, v + 0x42, nameLength * 2);
        *parent = Le64(v) & RefMask;
        const int n = NtfsUtf16ToUtf8(name, nameLength, leaf, capacity);
        return n < 0 ? n : 0;
    }
    return step < 0 ? step : ENoEnt;
}

int NtfsVolume::FreeClusters(uint64_t* out) {
    if (freeKnown_) { *out = freeClusters_; return 0; }
    NtfsStream stream{};
    if (int e = CollectAttribute(6, AttrData, nullptr, 0, &stream, nullptr)) return e;
    const uint64_t bitmapBytes = (info_.totalClusters + 7) / 8;
    if (stream.dataSize < bitmapBytes) { CloseStream(&stream); return EIo; }
    auto* chunk = static_cast<uint8_t*>(NtfsAllocate(65536));
    if (!chunk) { CloseStream(&stream); return ENoMem; }
    uint64_t used = 0;
    int error = 0;
    for (uint64_t at = 0; at < bitmapBytes && !error;) {
        const uint64_t n = bitmapBytes - at < 65536 ? bitmapBytes - at : 65536;
        const int got = ReadStream(&stream, at, chunk, n);
        if (got != int(n)) { error = got < 0 ? got : EIo; break; }
        for (uint64_t i = 0; i < n; ++i) {
            uint8_t b = chunk[i];
            const uint64_t bit = (at + i) * 8;
            if (bit + 8 > info_.totalClusters) b &= uint8_t((1u << (info_.totalClusters - bit)) - 1);
            used += uint64_t(__builtin_popcount(b));
        }
        at += n;
    }
    NtfsFree(chunk);
    CloseStream(&stream);
    if (error) return error;
    freeClusters_ = info_.totalClusters - used;
    freeKnown_ = true;
    *out = freeClusters_;
    return 0;
}

// ---------------------------------------------------------------- directories

int NtfsVolume::CompareUpcase(const char16_t* a, uint32_t an, const char16_t* b, uint32_t bn) const {
    const uint32_t n = an < bn ? an : bn;
    for (uint32_t i = 0; i < n; ++i) {
        const char16_t x = upcase_[uint16_t(a[i])], y = upcase_[uint16_t(b[i])];
        if (x != y) return x < y ? -1 : 1;
    }
    return an < bn ? -1 : an > bn ? 1 : 0;
}

int NtfsVolume::LoadIndexBlock(NtfsStream* allocation, uint64_t vcn, uint8_t** block, uint32_t depth) {
    if (!allocation || depth >= MaxIndexDepth) return EIo;
    const uint32_t size = info_.indexBlockSize;
    const uint64_t unit = size >= info_.clusterSize ? info_.clusterSize : 512;
    if (vcn > ~uint64_t{0} / unit) return EIo;
    const uint64_t offset = vcn * unit;
    if (offset > allocation->dataSize || size > allocation->dataSize - offset) return EIo;
    uint8_t* buffer = indexBlocks_ + uint64_t(depth) * size;
    if (int e = ReadNonResident(allocation, offset, buffer, size)) return e;
    if (int e = Fixup(buffer, size, "INDX")) return e;
    if (Le64(buffer + 0x10) != vcn) return EIo;
    *block = buffer;
    return 0;
}

namespace {
struct Visitor {
    NtfsDirCallback callback;
    void* context;
    uint64_t directory;
};
}

int NtfsVolume::WalkNode(NtfsStream* allocation, const uint8_t* entries, uint32_t bytes, uint32_t depth,
                         const char16_t* key, uint32_t keyLength, void* context,
                         uint64_t* found, bool* stop) {
    auto* visitor = static_cast<Visitor*>(context);
    auto descend = [&](uint64_t vcn) -> int {
        uint8_t* block;
        if (int e = LoadIndexBlock(allocation, vcn, &block, depth)) return e;
        const uint32_t entriesOffset = Le32(block + 0x18), indexLength = Le32(block + 0x1C);
        if (indexLength > info_.indexBlockSize - 0x18 || entriesOffset < 0x10 || entriesOffset > indexLength)
            return EIo;
        return WalkNode(allocation, block + 0x18 + entriesOffset, indexLength - entriesOffset, depth + 1,
                        key, keyLength, context, found, stop);
    };
    for (uint32_t at = 0; at + 0x10 <= bytes;) {
        const uint8_t* entry = entries + at;
        const uint32_t entryLength = Le16(entry + 8), keyBytes = Le16(entry + 10), flags = Le16(entry + 12);
        if (entryLength < 0x10 || entryLength % 8 || entryLength > bytes - at) return EIo;
        const bool sub = flags & 1, last = flags & 2;
        if (sub && entryLength < 0x18) return EIo;
        const uint64_t subVcn = sub ? Le64(entry + entryLength - 8) : 0;
        if (last) return sub ? descend(subVcn) : 0;
        if (keyBytes < 0x42 || 0x10u + keyBytes > entryLength - (sub ? 8u : 0u)) return EIo;
        const uint8_t* fileName = entry + 0x10;
        const uint32_t nameLength = fileName[0x40];
        const uint8_t ns = fileName[0x41];
        if (0x42 + nameLength * 2 > keyBytes) return EIo;
        char16_t name[255];
        Copy(name, fileName + 0x42, nameLength * 2);
        const uint64_t reference = Le64(entry) & RefMask;
        at += entryLength;
        if (key) {
            const int c = CompareUpcase(key, keyLength, name, nameLength);
            if (c < 0) return sub ? descend(subVcn) : 0;
            if (c == 0) {
                if (ns != NamespaceDos && nameLength == keyLength &&
                    Same(name, key, keyLength * 2)) {
                    *found = reference; *stop = true; return 0;
                }
                if (sub) {
                    if (int e = descend(subVcn)) return e;
                    if (*stop) return 0;
                }
            }
            continue;
        }
        if (sub) {
            if (int e = descend(subVcn)) return e;
            if (*stop) return 0;
        }
        if (ns == NamespaceDos) continue;
        if (visitor->directory == RootRecord && reference < 16) continue; // metafiles and "."
        char utf8[255 * 3 + 1];
        const int n = NtfsUtf16ToUtf8(name, nameLength, utf8, sizeof(utf8));
        if (n < 0) return EIo;
        NtfsDirEntry out{utf8, uint32_t(n), reference, Le64(fileName + 0x30),
                         (Le32(fileName + 0x38) & FileNameIndexPresent) != 0};
        if (!visitor->callback(visitor->context, out)) { *stop = true; return 0; }
    }
    return EIo; // missing end entry
}

int NtfsVolume::WalkIndex(uint64_t directory, const char16_t* key, uint32_t keyLength,
                          NtfsDirCallback callback, void* context, uint64_t* found) {
    const uint8_t* cached;
    if (int e = LoadRecord(directory, &cached)) return e;
    if (!(Le16(cached + 0x16) & 1) || (Le64(cached + 0x20) & RefMask)) return ENoEnt;
    if (!(Le16(cached + 0x16) & 2)) return ENotDir;
    NtfsStream root{}, allocation{};
    if (int e = CollectAttribute(directory, AttrIndexRoot, I30, 4, &root, nullptr)) return e == ENoEnt ? EIo : e;
    int error = 0;
    const uint8_t* value = root.residentData;
    if (!root.resident || root.dataSize < 0x20 || Le32(value) != AttrFileName || Le32(value + 4) != 1) error = EIo;
    uint32_t entriesOffset = 0, indexLength = 0;
    if (!error) {
        entriesOffset = Le32(value + 0x10); indexLength = Le32(value + 0x14);
        if (indexLength > root.dataSize - 0x10 || entriesOffset < 0x10 || entriesOffset > indexLength) error = EIo;
    }
    if (!error && (value[0x1C] & 1)) {
        error = CollectAttribute(directory, AttrIndexAllocation, I30, 4, &allocation, nullptr);
        if (!error && (allocation.resident || allocation.compressed)) error = EIo;
    }
    bool stop = false;
    Visitor visitor{callback, context, directory};
    if (!error)
        error = WalkNode(allocation.runCount ? &allocation : nullptr, value + 0x10 + entriesOffset,
                         indexLength - entriesOffset, 0, key, keyLength, &visitor, found, &stop);
    CloseStream(&root);
    CloseStream(&allocation);
    if (error) return error;
    return key && !stop ? ENoEnt : 0;
}

int NtfsVolume::Lookup(uint64_t directory, const char* name, uint32_t nameBytes, uint64_t* child) {
    if (!nameBytes || nameBytes > 255 * 4) return nameBytes ? ENameTooLong : EInval;
    if ((nameBytes == 1 && name[0] == '.') || (nameBytes == 2 && name[0] == '.' && name[1] == '.')) return EInval;
    for (uint32_t i = 0; i < nameBytes; ++i) if (name[i] == '/' || !name[i]) return EInval;
    char16_t key[255];
    const int keyLength = NtfsUtf8ToUtf16(name, nameBytes, key, 255);
    if (keyLength < 0) return keyLength == ENameTooLong ? ENameTooLong : ENoEnt;
    uint64_t found = 0;
    if (int e = WalkIndex(directory, key, uint32_t(keyLength), nullptr, nullptr, &found)) return e;
    if (directory == RootRecord && found < 16) return ENoEnt;
    // The entry must name an in-use base record.
    const uint8_t* cached;
    if (int e = LoadRecord(found, &cached)) return e == ENoEnt ? EIo : e;
    if (!(Le16(cached + 0x16) & 1) || (Le64(cached + 0x20) & RefMask)) return EIo;
    *child = found;
    return 0;
}

int NtfsVolume::LookupPath(const char* path, uint64_t* record) {
    uint64_t current = RootRecord;
    const char* p = path;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') ++p;
        const uint32_t length = uint32_t(p - start);
        if (length == 1 && start[0] == '.') continue;
        if (length == 2 && start[0] == '.' && start[1] == '.') {
            if (current != RootRecord) {
                char leaf[255 * 3 + 1];
                uint64_t parent;
                if (int e = ParentOf(current, &parent, leaf, sizeof(leaf))) return e;
                current = parent;
            }
            continue;
        }
        uint64_t next;
        if (int e = Lookup(current, start, length, &next)) return e;
        current = next;
    }
    *record = current;
    return 0;
}

int NtfsVolume::ReadDirectory(uint64_t directory, NtfsDirCallback callback, void* context) {
    if (!callback) return EInval;
    uint64_t unused = 0;
    return WalkIndex(directory, nullptr, 0, callback, context, &unused);
}

} // namespace brook
