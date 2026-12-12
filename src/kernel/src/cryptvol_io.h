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

// One plaintext unit remembered from the last partial (read-modify-write)
// write, so repeated small metadata writes to one unit (the file's inode on
// every append chunk, the superblock counters) skip the read. Every write
// pass that covers the cached unit replaces or drops it, and a failed lower
// write drops it; the caller drops it on discard (UNMAP). Only cryptvol
// writes the data area while the volume is mounted.
struct CryptVolEdgeCache {
    uint8_t* plain = nullptr; // one unit, or null to disable
    uint64_t unit = 0;
    bool valid = false;
    uint64_t hits = 0;
    void Drop() { valid = false; }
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
        for (uint64_t i = 0; i < units; ++i) io.decrypt(unit + i, out + done + i * U);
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
            if (cacheable && edge->valid && edge->unit == at) {
                __builtin_memcpy(into, edge->plain, U);
                ++edge->hits;
                return 0;
            }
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
            // new plaintext of a partial edge, drop anything older.
            if (edge->valid && edge->unit >= unit && edge->unit < unit + units) edge->Drop();
            if (head || tailPartial) {
                const uint64_t keep = tailPartial ? unit + units - 1 : unit;
                __builtin_memcpy(edge->plain, staging + (keep - unit) * U, U);
                edge->unit = keep;
                edge->valid = true;
            }
        }
        for (uint32_t i = 0; i < units; ++i) io.encrypt(unit + i, staging + uint64_t(i) * U);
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
