#include "stall_record.h"
#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"
#include "strong_random.h"
#include "tsc_clock.h"
#include "kprintf.h"

namespace brook {
namespace {
using namespace stallrec;

uint64_t g_base;          // physical base, 0: unavailable
uint8_t* g_region;        // direct-map view
uint64_t g_bootTag;
uint64_t g_sequence;      // last committed sequence
uint32_t g_writer;        // try-lock: 0 free, 1 held
uint32_t g_writerSlot;
// The previous boot's slot, copied out before this boot writes the region.
alignas(8) uint8_t g_previous[SlotBytes];
bool g_previousValid;

Header* SlotHeader(uint32_t slot) { return reinterpret_cast<Header*>(g_region + slot * SlotBytes); }
uint8_t* SlotPayload(uint32_t slot) { return g_region + slot * SlotBytes + HeaderBytes; }

uint64_t NowNs() { return TscClockAvailable() ? TscClockReadNs() : 0; }

// A platform reset discards dirty cache lines, so a record still sitting in
// L3 would be lost. Write each line back to DRAM explicitly.
void FlushLines(const void* start, uint64_t bytes)
{
    constexpr uint64_t Line = 64;
    const uint64_t first = reinterpret_cast<uint64_t>(start) & ~(Line - 1);
    const uint64_t end = reinterpret_cast<uint64_t>(start) + bytes;
    for (uint64_t p = first; p < end; p += Line)
        __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}
} // namespace

void StallRecordBootLoad()
{
    const uint64_t base = PmmStallRecordBase();
    if (!base) { KPrintf("stall-record: no region in this memory map\n"); return; }
    uint8_t* region = reinterpret_cast<uint8_t*>(PhysToVirt(PhysicalAddress(base)).raw());
    g_region = region;
    bool valid[Slots]{};
    uint64_t seq[Slots]{};
    for (uint32_t s = 0; s < Slots; ++s) {
        const Header& h = *SlotHeader(s);
        valid[s] = SlotValid(h, reinterpret_cast<const uint64_t*>(SlotPayload(s)), base);
        seq[s] = h.sequence;
    }
    const int newest = NewestSlot(valid[0], seq[0], valid[1], seq[1]);
    if (newest >= 0) {
        __builtin_memcpy(g_previous, region + uint32_t(newest) * SlotBytes, SlotBytes);
        g_previousValid = true;
        const Header& h = *reinterpret_cast<const Header*>(g_previous);
        KPrintf("stall-record: previous boot record found: reason=%u sequence=%lu bytes=%u written_ns=%lu tag=%lx\n",
                h.reason, (unsigned long)h.sequence, h.payloadBytes, (unsigned long)h.writtenNs,
                (unsigned long)h.bootTag);
    } else {
        KPrintf("stall-record: no previous record (slots valid %d/%d)\n", int(valid[0]), int(valid[1]));
    }
    // Invalidate both slots: a later boot must never report this boot's
    // predecessor again, even if this boot never writes a record.
    for (uint32_t s = 0; s < Slots; ++s) { SlotHeader(s)->magic = 0; FlushLines(SlotHeader(s), HeaderBytes); }
    uint64_t tag = 0;
    if (!RdrandU64(&tag)) {
        uint32_t lo, hi;
        __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
        tag = (uint64_t(hi) << 32) | lo;
    }
    g_bootTag = tag;
    __atomic_store_n(&g_base, base, __ATOMIC_RELEASE);
    KPrintf("stall-record: region %lx..%lx armed\n", (unsigned long)base, (unsigned long)(base + RegionBytes));
}

bool StallRecordAvailable() { return __atomic_load_n(&g_base, __ATOMIC_ACQUIRE) != 0; }
uint64_t StallRecordPhysBase() { return __atomic_load_n(&g_base, __ATOMIC_ACQUIRE); }

uint8_t* StallRecordBegin(bool force)
{
    if (!StallRecordAvailable()) return nullptr;
    uint32_t expected = 0;
    // force: every other CPU is parked, so a writer they abandoned mid-record
    // can never finish; take the slot over.
    if (force) __atomic_store_n(&g_writer, 1u, __ATOMIC_SEQ_CST);
    else if (!__atomic_compare_exchange_n(&g_writer, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return nullptr;
    const uint32_t slot = SlotFor(__atomic_load_n(&g_sequence, __ATOMIC_RELAXED) + 1);
    g_writerSlot = slot;
    // Invalidate the slot being rewritten; the other slot keeps the last complete record.
    __atomic_store_n(&SlotHeader(slot)->magic, uint64_t(0), __ATOMIC_RELAXED);
    FlushLines(SlotHeader(slot), HeaderBytes);
    return SlotPayload(slot);
}

void StallRecordCommit(Reason reason, uint32_t bytes)
{
    const uint32_t slot = g_writerSlot;
    if (bytes > PayloadMax) bytes = uint32_t(PayloadMax);
    // Pad to whole words with zeros so the checksum covers defined bytes.
    uint8_t* payload = SlotPayload(slot);
    while (bytes & 7) payload[bytes++] = 0;
    const uint64_t sequence = __atomic_load_n(&g_sequence, __ATOMIC_RELAXED) + 1;
    Header h{};
    h.magic = 0;
    h.version = Version;
    h.reason = uint32_t(reason);
    h.sequence = sequence;
    h.physBase = g_base;
    h.writtenNs = NowNs();
    h.payloadBytes = bytes;
    h.bootTag = g_bootTag;
    h.magic = Magic;
    h.checksum = SlotChecksum(h, reinterpret_cast<const uint64_t*>(payload));
    Header* out = SlotHeader(slot);
    FlushLines(payload, bytes);
    // Header body first, magic last: a reset between the two leaves an
    // invalid slot rather than a valid header over a stale payload.
    h.magic = 0;
    *out = h;
    FlushLines(out, HeaderBytes);
    __atomic_store_n(&out->magic, Magic, __ATOMIC_RELEASE);
    FlushLines(out, HeaderBytes);
    __atomic_store_n(&g_sequence, sequence, __ATOMIC_RELEASE);
    __atomic_store_n(&g_writer, 0u, __ATOMIC_RELEASE);
}

bool StallRecordPrevious(Header& header, const uint8_t*& payload)
{
    if (!g_previousValid) return false;
    __builtin_memcpy(&header, g_previous, sizeof(header));
    payload = g_previous + HeaderBytes;
    return true;
}

} // namespace brook
