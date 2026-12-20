#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <vector>
#include "GoldenWriter.h"
#include "panic_journal.h"

namespace brook::journal_io {
using golden::Record;
constexpr uint64_t Seed = 0x42524b50414e3031;
constexpr uint32_t Sector = PanicJournalSector;
constexpr uint32_t Maximum = PanicJournalPayloadMax;
enum Operation : uint8_t { Inspect, Ranked, Latest, Write };
enum Layout : uint8_t {
    Empty, First, Both, Reversed, Equal, Exhausted, Junk, TornFirst, TornSecond,
    BadPayload, BadVersion, ZeroSequence, ZeroBytes, TooLong, BadHeader
};
enum Fault : uint8_t { Fail, Tear, Flip };

struct Case {
    Operation operation;
    Layout layout;
    uint32_t index = 0;
    uint32_t length = Sector + 1;
    uint32_t at = 0;
    Fault fault = Fail;
    bool absent = false;
    uint32_t salt = 1;
};

inline Record Inputs(const Case& c) {
    Record record;
    record.U8(c.operation).U8(c.layout).U32(c.index).U32(c.length)
          .U32(c.at).U8(c.fault).Bool(c.absent).U32(c.salt);
    return record;
}

using Bytes = std::vector<uint8_t>;
inline Bytes Pattern(uint32_t length, uint32_t salt) {
    Bytes data(length);
    for (uint32_t i = 0; i < length; ++i) data[i] = uint8_t(i * 29 + salt + (i >> 8));
    return data;
}

// Construct media independently of the Io templates. Only the used sectors need storage.
inline Bytes Slot(uint64_t sequence, uint32_t length, uint32_t salt, Layout layout) {
    auto data = Pattern(length, salt);
    Bytes slot(Sector + ((length + Sector - 1) / Sector) * Sector, 0);
    std::copy(data.begin(), data.end(), slot.begin() + Sector);
    auto* header = slot.data();
    std::memcpy(header, "BRKPAN01", 8);
    PanicJournalPut32(header + 8, layout == BadVersion ? 2 : 1);
    PanicJournalPut32(header + 12, layout == TooLong ? Maximum + 1 : layout == ZeroBytes ? 0 : length);
    PanicJournalPut64(header + 16, layout == ZeroSequence ? 0 : sequence);
    PanicJournalPut32(header + 24, PanicJournalCrc(data.data(), length));
    PanicJournalPut32(header + 28, PanicJournalCrc(header, Sector));
    if (layout == BadPayload) slot[Sector] ^= 1;
    if (layout == BadHeader) slot[Sector - 1] ^= 1;
    return slot;
}

struct MemoryDisk {
    const Case& test;
    std::array<Bytes, 2> slots{Bytes(Sector), Bytes(Sector)};
    Record trace;
    uint32_t calls = 0;

    explicit MemoryDisk(const Case& c) : test(c), trace(Inputs(c)) {
        switch (c.layout) {
        case Empty: break;
        case Junk: slots[0][0] = 1; break;
        case TornFirst: case TornSecond:
            slots[c.layout == TornSecond] = Slot(1, 1, c.salt, BadHeader);
            break;
        default:
            slots[0] = Slot(c.layout == Exhausted ? UINT64_MAX : 2, Sector + 1, c.salt, First);
            if (c.layout != First && c.layout != Exhausted)
                slots[1] = Slot(c.layout == Equal ? 2 : c.layout == Reversed ? 1 : 3,
                                Sector * 2 + 7, c.salt + 1, c.layout);
        }
    }

    uint8_t* address(uint32_t sector) {
        assert(sector < PanicJournalSectors);
        auto& slot = slots[sector / PanicJournalSlotSectors];
        size_t offset = (sector % PanicJournalSlotSectors) * Sector;
        if (offset + Sector > slot.size()) slot.resize(offset + Sector);
        return slot.data() + offset;
    }

    bool read(uint32_t sector, uint8_t* bytes) {
        trace.U8('r').U32(sector);
        if (++calls == test.at && test.fault != Flip) return false;
        std::memcpy(bytes, address(sector), Sector);
        if (calls == test.at) bytes[0] ^= 1;
        return true;
    }

    bool write(uint32_t sector, const uint8_t* bytes) {
        trace.U8('w').U32(sector);
        for (unsigned i = 0; i < Sector; ++i) trace.U8(bytes[i]);
        if (++calls == test.at && test.fault != Flip) {
            if (test.fault == Tear) std::memcpy(address(sector), bytes, 173);
            return false;
        }
        std::memcpy(address(sector), bytes, Sector);
        return true;
    }

    bool flush() {
        trace.U8('f');
        return ++calls != test.at || test.fault == Flip;
    }
};

struct Original {
    static PanicJournalResult Call(const Case& c, MemoryDisk& disk, uint8_t* buffer, PanicJournalRecord& record) {
        switch (c.operation) {
        case Inspect: return PanicJournalInspect(disk, c.index, record);
        case Ranked: return PanicJournalReadRanked(disk, buffer, c.length, record, c.index);
        case Latest: return PanicJournalReadLatest(disk, buffer, c.length, record);
        case Write: return PanicJournalWrite(disk, buffer, c.length);
        }
        std::abort();
    }
};

template<class Implementation>
Record Run(const Case& c, uint32_t* calls = nullptr) {
    MemoryDisk disk(c);
    const unsigned protectedSlot = c.layout == Both || c.layout == TornSecond ? 1 : 0;
    Bytes old = disk.slots[protectedSlot];
    // A guard byte catches overruns, and a sentinel exposes partial writes even after failure.
    const auto size = std::min(c.length, Maximum) + 1;
    auto buffer = c.operation == Write ? Pattern(size, c.salt + 2) : Bytes(size, 0xa5);
    PanicJournalRecord record{true, true, true, UINT64_MAX, UINT32_MAX, UINT32_MAX};
    auto status = Implementation::Call(c, disk, c.absent ? nullptr : buffer.data(), record);
    if (c.operation == Write && c.layout != Empty && c.fault != Flip)
        assert(old == disk.slots[protectedSlot]);
    if (calls) *calls = disk.calls;
    disk.trace.U32(static_cast<uint32_t>(status)).Bool(record.valid).Bool(record.blank)
              .Bool(record.recognized).U64(record.sequence).U32(record.bytes).U32(record.checksum);
    for (auto byte : buffer) disk.trace.U8(byte);
    return disk.trace;
}

template<class Visit>
void Fixtures(Visit visit) {
    for (auto layout : {Empty, First, Both, Reversed, Equal, Exhausted, Junk, TornFirst, TornSecond,
                        BadPayload, BadVersion, ZeroSequence, ZeroBytes, TooLong, BadHeader}) {
        for (auto op : {Inspect, Ranked, Latest, Write}) {
            visit(Case{op, layout, 0, 1536});
            if (op == Inspect || op == Ranked) visit(Case{op, layout, 1, 1536});
        }
    }
    for (auto op : {Inspect, Ranked, Latest, Write}) {
        visit(Case{op, Both, UINT32_MAX});
        visit(Case{op, Both, 0, 1, 0, Fail, true});
        for (auto size : {0u, 1u, Sector - 1, Sector, Sector + 1, Maximum, Maximum + 1})
            visit(Case{op, First, 0, size});
        Case example{op, Both, 0, Sector * 2 + 7};
        uint32_t calls;
        Run<Original>(example, &calls);
        for (example.at = 1; example.at <= calls; ++example.at)
            for (auto fault : {Fail, Tear, Flip}) {
                example.fault = fault;
                visit(example);
            }
    }
}
} // namespace brook::journal_io
