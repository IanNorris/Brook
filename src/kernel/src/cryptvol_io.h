#pragma once
#include <stddef.h>
#include <stdint.h>

// Batched BRKVOL1 block adapter (12 Dec, io-perf). Plaintext unit N is
// ciphertext unit N; each 4 KiB unit has its own XTS tweak, so a run of units
// can move to and from the lower device in ONE request and be transformed
// unit by unit in memory. The previous adapter issued one lower request per
// 4 KiB unit, which on USB BOT is one CBW/data/CSW exchange each (about
// 120-150 us on the RTX Lexar): ~30 MB/s regardless of the request size above.
//
// Lower (the caller's adapter) provides:
//   int  read(uint64_t unit, uint32_t count, uint8_t* out);     // ciphertext; 0 or -errno
//   int  write(uint64_t unit, uint32_t count, uint8_t* cipher); // 0 or -errno
//   void decrypt(uint64_t unit, uint8_t* data);                 // one unit in place
//   void encrypt(uint64_t unit, uint8_t* data);                 // one unit in place
//   void transform(uint64_t unit, uint32_t count, uint8_t* data, bool encrypt);
//                                    // a run of units in place (may run in parallel)
//   void wipe(void* data, size_t bytes);
//
// Semantics match the per-unit adapter: a write is issued in ascending unit
// order and stops at the first failure; partial units are read, merged and
// rewritten whole (read-modify-write). Plaintext never reaches the lower
// device, and plaintext left in the staging buffer is wiped before return.
// The caller serializes calls per volume and bounds-checks offset/length.
namespace brook {

constexpr uint32_t CryptVolUnitBytes = 4096;

struct CryptVolIoStats {
    uint64_t reads = 0, writes = 0;            // adapter calls
    uint64_t readBytes = 0, writeBytes = 0;    // plaintext bytes requested
    uint64_t lowerReads = 0, lowerWrites = 0;  // lower device requests
    uint64_t lowerReadUnits = 0, lowerWriteUnits = 0;
    uint64_t rmwUnits = 0;                     // partial units read for a merge
    uint64_t errors = 0;
};

// Plaintext of the last partially written units (two slots, least recently
// used replaced), so repeated small metadata writes skip the read: the file's
// inode after every append transaction and the superblock counters on every
// sync alternate between two units. Every write pass that covers a cached
// unit replaces or drops it, and a failed lower write drops everything; the
// caller drops everything on discard (UNMAP). Only cryptvol writes the data
// area while the volume is mounted.
struct CryptVolEdgeCache {
    static constexpr unsigned Slots = 2;
    uint8_t* plain = nullptr; // Slots units, or null to disable
    uint64_t unit[Slots]{};
    bool valid[Slots]{};
    uint64_t used[Slots]{};
    uint64_t clock = 0, hits = 0;
    void Drop() { for (auto& v : valid) v = false; }
    bool Holds(uint64_t at) const { return Find(at) >= 0; }
    int Find(uint64_t at) const {
        for (unsigned i = 0; i < Slots; ++i) if (valid[i] && unit[i] == at) return int(i);
        return -1;
    }
    void DropRange(uint64_t first, uint64_t count) {
        for (unsigned i = 0; i < Slots; ++i) if (valid[i] && unit[i] >= first && unit[i] - first < count) valid[i] = false;
    }
    bool Load(uint64_t at, uint8_t* into) {
        const int i = Find(at);
        if (i < 0) return false;
        __builtin_memcpy(into, plain + uint64_t(i) * CryptVolUnitBytesForCache, CryptVolUnitBytesForCache);
        used[i] = ++clock;
        ++hits;
        return true;
    }
    void Keep(uint64_t at, const uint8_t* from) {
        int slot = Find(at);
        for (unsigned i = 0; slot < 0 && i < Slots; ++i) if (!valid[i]) slot = int(i);
        if (slot < 0) slot = used[0] <= used[1] ? 0 : 1;
        __builtin_memcpy(plain + uint64_t(slot) * CryptVolUnitBytesForCache, from, CryptVolUnitBytesForCache);
        unit[slot] = at;
        valid[slot] = true;
        used[slot] = ++clock;
    }
    static constexpr uint64_t CryptVolUnitBytesForCache = 4096;
};

template<class Lower>
int CryptVolReadSpan(Lower& io, uint64_t offset, uint8_t* out, uint64_t len,
                     uint8_t* staging, uint32_t maxUnits, CryptVolIoStats* stats = nullptr)
{
    constexpr uint64_t U = CryptVolUnitBytes;
    if (!maxUnits) maxUnits = 1;
    if (stats) { ++stats->reads; stats->readBytes += len; }
    uint64_t done = 0;
    while (done < len) {
        const uint64_t at = offset + done, unit = at / U, within = at % U, left = len - done;
        if (within || left < U) {
            // Partial unit: decrypt a whole unit in staging, copy the slice.
            const int error = io.read(unit, 1, staging);
            if (stats) { ++stats->lowerReads; ++stats->lowerReadUnits; }
            if (error) { if (stats) ++stats->errors; io.wipe(staging, U); return error; }
            io.decrypt(unit, staging);
            const uint64_t chunk = (U - within) < left ? (U - within) : left;
            __builtin_memcpy(out + done, staging + within, chunk);
            io.wipe(staging, U);
            done += chunk;
            continue;
        }
        // Whole units: ciphertext straight into the caller's buffer, then
        // decrypt in place. One lower request per run of up to maxUnits.
        uint64_t units = left / U;
        if (units > maxUnits) units = maxUnits;
        const int error = io.read(unit, static_cast<uint32_t>(units), out + done);
        if (stats) { ++stats->lowerReads; stats->lowerReadUnits += units; }
        if (error) { if (stats) ++stats->errors; return error; }
        io.transform(unit, static_cast<uint32_t>(units), out + done, false);
        done += units * U;
    }
    return 0;
}

template<class Lower>
int CryptVolWriteSpan(Lower& io, uint64_t offset, const uint8_t* in, uint64_t len,
                      uint8_t* staging, uint32_t stagingUnits, CryptVolIoStats* stats = nullptr,
                      CryptVolEdgeCache* edge = nullptr)
{
    constexpr uint64_t U = CryptVolUnitBytes;
    if (!stagingUnits) stagingUnits = 1;
    if (stats) { ++stats->writes; stats->writeBytes += len; }
    uint64_t done = 0;
    while (done < len) {
        const uint64_t at = offset + done, unit = at / U, within = at % U, left = len - done;
        const uint64_t room = uint64_t(stagingUnits) * U - within;
        const uint64_t chunk = left < room ? left : room;
        const uint64_t end = within + chunk;              // bytes from the first unit's start
        const uint32_t units = static_cast<uint32_t>((end + U - 1) / U);
        auto fail = [&](int error) {
            if (stats) ++stats->errors;
            io.wipe(staging, uint64_t(units) * U);
            return error;
        };
        const bool cacheable = edge && edge->plain;
        auto loadEdge = [&](uint64_t at, uint8_t* into) {
            if (stats) ++stats->rmwUnits;
            if (cacheable && edge->Load(at, into)) return 0;
            if (stats) { ++stats->lowerReads; ++stats->lowerReadUnits; }
            if (const int error = io.read(at, 1, into)) return error;
            io.decrypt(at, into);
            return 0;
        };
        const bool head = within != 0;
        const bool tailPartial = (end % U) && !(units == 1 && within);
        if (head)
            if (const int error = loadEdge(unit, staging)) return fail(error);
        if (tailPartial)
            if (const int error = loadEdge(unit + units - 1, staging + uint64_t(units - 1) * U))
                return fail(error);
        __builtin_memcpy(staging + within, in + done, chunk);
        if (cacheable) {
            // The pass rewrites every unit in [unit, unit + units): keep the
            // new plaintext of its partial edges, drop anything older.
            edge->DropRange(unit, units);
            if (head) edge->Keep(unit, staging);
            if (tailPartial) edge->Keep(unit + units - 1, staging + uint64_t(units - 1) * U);
        }
        io.transform(unit, units, staging, true);
        // Staging now holds only ciphertext.
        if (stats) { ++stats->lowerWrites; stats->lowerWriteUnits += units; }
        if (const int error = io.write(unit, units, staging)) {
            if (stats) ++stats->errors;
            if (cacheable) edge->Drop(); // the device may hold either image
            return error;
        }
        done += chunk;
    }
    return 0;
}

} // namespace brook
