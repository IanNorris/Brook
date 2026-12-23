#pragma once
// Corpus for HwFormatPciFunction (hw_inventory_format.h, task #121) on a text that already holds output.
//
// hw_inventory.cpp appends one function after another into the same HwText, so a real call starts from a
// non-empty text (the terminator restore at the incoming length) or from an overflowed one. The corpus in
// ../hw_inventory_pci/HwInventoryPciCorpus.h always starts from an empty text, so it never reaches those
// paths (bulk review #137 F3). This corpus keeps the same configuration spaces and adds the resume paths:
// a scenario writes a prefix into the text, then makes one or more formatter calls on that same text.
//
// Each call records every configuration read it makes, in order, and each read is answered per call: a
// replay answers call i's read at offset o with the value the golden recorded for call i at offset o.
#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

#include "GoldenWriter.h"
#include "../hw_inventory_pci/HwInventoryPciCorpus.h"
#include "hw_inventory_format.h"

namespace brook::pci_resume_corpus {

using pci_corpus::Config;
using pci_corpus::ConfigWords;
using pci_corpus::FullBuffer;
using pci_corpus::FunctionBus;
using pci_corpus::FunctionDevice;
using pci_corpus::FunctionNumber;
using pci_corpus::Read;

// Seeds the random walk scenarios; the golden's source digest is of the sources, not of this seed.
constexpr uint64_t ResumeSeed = 0x726573756d706369ULL;  // "resumpci"
constexpr unsigned RandomWalkScenarios = 64;
// Seeds the live scenarios the parity test adds (BROOK_PARITY_CASES); the golden does not record them.
constexpr uint64_t LiveResumeSeed = 0x6c697665726573ULL;  // "liveres"
// A small text, so a prefix reaches the terminator restore at its very end.
constexpr unsigned BoundaryCapacity = 96;
// The prefix the overflowed scenario writes past the capacity of its text.
constexpr unsigned OverflowCapacity = 64;
constexpr unsigned OverflowPrefixLength = 80;
// Capacities the random walk scenarios draw from: tiny (capacity exhausted inside a call), small, full.
constexpr unsigned WalkCapacities[] = {17, 128, 512, FullBuffer};
constexpr unsigned WalkCapacityCount = sizeof(WalkCapacities) / sizeof(WalkCapacities[0]);

// Layout of the random walk generator. Capability slots sit in the conventional list area, extended slots in
// the extended area; both are dword aligned. Resizable BAR current sizes stay below the shift limit (see
// RandomWalkConfig), so no sampled case reaches the undefined C++ shift.
constexpr uint32_t ConventionalListFirst = 0x40;
constexpr uint32_t ConventionalListLast = 0xfc;
constexpr uint32_t ExtendedListFirst = 0x100;
constexpr uint32_t ExtendedListLast = 0xffc;
constexpr unsigned MaximumConventionalSlots = 6;
constexpr unsigned MaximumExtendedSlots = 8;
// The device controls the 6-bit current-size field. Values 0 to 43 print a size; 44 to 63 print the raw field
// (see FormatResizableBarCapability in hw_inventory_format.h), so the walks sample all 64 values.
constexpr uint32_t ResizableBarCurrentSizeValues = 64;
// Fixed resizable BAR fields the corpus always records: the last size, the first raw field, the last raw field.
constexpr uint32_t ResizableBarFixedFields[] = {43, 44, 63};
// Long forward chains: one more slot than the C++ visit limit (96), so the walk stops at the limit.
constexpr unsigned LongChainSlots = 100;
constexpr uint32_t ExtendedChainStep = 16;
constexpr uint32_t ResizableBarMaximumEntries = 6;
constexpr uint32_t ResizableBarEntryPayloadBytes = 8;
constexpr uint32_t CapabilityStatusBit = 1u << 20;
constexpr uint32_t HeaderTypeShift = 16;
constexpr uint32_t HeaderTypeMask = 0x00ff0000u;
constexpr unsigned HeaderTypeChoices = 3;
constexpr uint32_t CapabilityNextShift = 8;
constexpr uint32_t ExtendedVersionShift = 16;
constexpr uint32_t ExtendedNextShift = 20;
constexpr uint32_t ResizableBarCountShift = 5;
constexpr uint32_t ResizableBarCurrentSizeShift = 8;
constexpr uint32_t ResizableBarHighPayloadMask = 0xffff0000u;
constexpr uint32_t ResizableBarCapabilityId = 0x0015;
constexpr uint32_t CapabilityHighPayloadMask = 0xffff0000u;
constexpr uint32_t CapabilityPointerAlignment = 4;

// A dword past the 4 KiB space reads as all ones, as an absent register does (the C++ extended walk stops on
// that value). Random walks can point a payload past the end, so the readers answer through this function.
constexpr uint32_t UnreadableWord = 0xffffffffu;
inline uint32_t ReadConfigWord(const Config& config, uint16_t offset) {
    return offset / 4 < ConfigWords ? config[offset / 4] : UnreadableWord;
}

// One formatter call: the configuration space it reads and whether it is an extended formatting.
struct Call {
    Config config;
    bool extended;
};

// A text prefix written before the calls, then the calls, all on one HwText of this capacity.
struct Scenario {
    std::string prefix;
    unsigned capacity;
    std::vector<Call> calls;
};

inline uint32_t RandomPointer(golden::SplitMix64& random, uint32_t firstOffset, uint32_t lastOffset) {
    const uint32_t slots = (lastOffset - firstOffset) / CapabilityPointerAlignment + 1;
    return firstOffset + CapabilityPointerAlignment * uint32_t(random.NextBelow(slots));
}

// A configuration space whose capability and extended lists are populated by random walks: random words
// everywhere, the status bit that enables the conventional list, random header types, then chained slots
// whose next pointers are random (loops, zero terminators and visit limits included). Resizable BARs get
// random entries whose current-size fields span all 64 values.
inline Config RandomWalkConfig(golden::SplitMix64& random) {
    Config config{};
    for (uint32_t& word : config) word = random.NextU32();
    config[0x04 / 4] |= CapabilityStatusBit;
    config[0x0c / 4] = (config[0x0c / 4] & ~HeaderTypeMask) | (uint32_t(random.NextBelow(HeaderTypeChoices)) << HeaderTypeShift);

    const unsigned capCount = 1 + unsigned(random.NextBelow(MaximumConventionalSlots));
    std::vector<uint32_t> caps;
    for (unsigned i = 0; i < capCount; ++i) caps.push_back(RandomPointer(random, ConventionalListFirst, ConventionalListLast));
    config[0x34 / 4] = caps[0];
    const uint32_t capIds[] = {0x01, 0x05, 0x10, 0x11, 0x13, 0x27};
    for (unsigned i = 0; i < capCount; ++i) {
        uint32_t next = 0;
        if (i + 1 < capCount) {
            next = caps[i + 1];
        } else if (random.NextBelow(4) != 0) {
            next = RandomPointer(random, ConventionalListFirst, ConventionalListLast);
        }
        const uint32_t id = capIds[random.NextBelow(sizeof(capIds) / sizeof(capIds[0]))];
        const uint32_t payload = random.NextU32() & CapabilityHighPayloadMask;
        config[caps[i] / 4] = id | (next << CapabilityNextShift) | payload;
    }

    // One walk in four is a long forward chain: the C++ walk stops at a next pointer that is not above its
    // offset, so only strictly increasing chains reach the visit limit. Its slots are 16 bytes apart from the
    // list start, carry no resizable BAR payload (which could overwrite a later header), and end at the limit.
    if (random.NextBelow(4) == 0) {
        const uint32_t longIds[] = {0x0001, 0x0002, 0x0003, 0x0004, 0x000b, 0x000d, 0x0010, 0x0019, 0x0023};
        for (unsigned i = 0; i < LongChainSlots; ++i) {
            const uint32_t off = ExtendedListFirst + ExtendedChainStep * i;
            const uint32_t next = i + 1 < LongChainSlots ? off + ExtendedChainStep : 0;
            const uint32_t id = longIds[random.NextBelow(sizeof(longIds) / sizeof(longIds[0]))];
            config[off / 4] = id | (1u << ExtendedVersionShift) | (next << ExtendedNextShift);
        }
        return config;
    }

    const unsigned extCount = 1 + unsigned(random.NextBelow(MaximumExtendedSlots));
    std::vector<uint32_t> exts;
    // The walk starts at 0x100 (PciExtendedCapabilityStart), so the first slot is there; the rest are random.
    exts.push_back(ExtendedListFirst);
    for (unsigned i = 1; i < extCount; ++i) exts.push_back(RandomPointer(random, ExtendedListFirst, ExtendedListLast));
    const uint32_t extIds[] = {0x0001, 0x0002, 0x0003, 0x0004, 0x000b, 0x000d, 0x0010, 0x0015, 0x0019, 0x0023};
    for (unsigned i = 0; i < extCount; ++i) {
        uint32_t next = 0;
        if (i + 1 < extCount) {
            next = exts[i + 1];
        } else if (random.NextBelow(3) == 0) {
            // A loop back to the first slot: a walk like this ends only at its visit limit.
            next = exts[0];
        } else if (random.NextBelow(4) != 0) {
            next = RandomPointer(random, ExtendedListFirst, ExtendedListLast);
        }
        const uint32_t id = extIds[random.NextBelow(sizeof(extIds) / sizeof(extIds[0]))];
        const uint32_t version = 1 + uint32_t(random.NextBelow(2));
        config[exts[i] / 4] = id | (version << ExtendedVersionShift) | (next << ExtendedNextShift);
        if (id == ResizableBarCapabilityId) {
            const uint32_t entries = 1 + uint32_t(random.NextBelow(ResizableBarMaximumEntries));
            const uint32_t end = exts[i] + ResizableBarEntryPayloadBytes * entries + ResizableBarEntryPayloadBytes;
            if (end > ExtendedListLast) continue;
            for (uint32_t e = 0; e < entries; ++e) {
                const uint32_t capabilityWord = exts[i] + ResizableBarEntryPayloadBytes * e + 4;
                config[capabilityWord / 4] = random.NextU32();
                const uint32_t controlWord = exts[i] + ResizableBarEntryPayloadBytes * (e + 1);
                const uint32_t currentSize = uint32_t(random.NextBelow(ResizableBarCurrentSizeValues));
                const uint32_t control = (e & 7u) | (entries << ResizableBarCountShift) |
                                         (currentSize << ResizableBarCurrentSizeShift);
                config[controlWord / 4] = control | (random.NextU32() & ResizableBarHighPayloadMask);
            }
        }
    }
    return config;
}

// One random walk scenario: a prefix naming its index, then one to three random spaces at a random capacity.
inline Scenario WalkScenario(golden::SplitMix64& random, unsigned index) {
    Scenario scenario;
    scenario.prefix = "walk " + std::to_string(index) + ": ";
    scenario.capacity = WalkCapacities[random.NextBelow(WalkCapacityCount)];
    const unsigned calls = 1 + unsigned(random.NextBelow(3));
    for (unsigned c = 0; c < calls; ++c) {
        const bool extended = random.NextBelow(2) == 0;
        scenario.calls.push_back(Call{RandomWalkConfig(random), extended});
    }
    return scenario;
}

// Calls every scenario of the corpus, in the order the golden records them.
template <class Visit>
void ForEachResumeScenario(Visit visit) {
    std::vector<pci_corpus::Case> cases;
    pci_corpus::ForEachPciCase([&](const pci_corpus::Case& c) { cases.push_back(c); });
    const size_t n = cases.size();

    // Every golden space: a fixed prefix, then the call for that space, then the call for the next one.
    for (size_t k = 0; k < n; ++k) {
        const pci_corpus::Case& first = cases[k];
        const pci_corpus::Case& second = cases[(k + 1) % n];
        visit(Scenario{"fn 1: ", FullBuffer,
                       {Call{first.config, first.extended}, Call{second.config, second.extended}}});
    }

    // The prefix ends at or just past the capacity: the next append must restore the terminator or overflow.
    for (const unsigned length : {BoundaryCapacity - 2, BoundaryCapacity - 1, BoundaryCapacity, BoundaryCapacity + 3}) {
        visit(Scenario{std::string(length, 'p'), BoundaryCapacity,
                       {Call{cases[0].config, cases[0].extended}, Call{cases[1].config, cases[1].extended}}});
    }

    // The text already overflowed: every later append is dropped, and the text stays as the prefix left it.
    visit(Scenario{std::string(OverflowPrefixLength, 'o'), OverflowCapacity,
                   {Call{cases[0].config, cases[0].extended}, Call{cases[1].config, cases[1].extended}}});

    // The capacity runs out inside the first call, and with no capacity at all.
    visit(Scenario{"", 40, {Call{cases[0].config, cases[0].extended}}});
    visit(Scenario{"", 0, {Call{cases[0].config, cases[0].extended}}});

    // The fixed resizable BAR fields: one extended space per field, in a fresh text.
    for (const uint32_t field : ResizableBarFixedFields) {
        Config config{};
        config[ExtendedListFirst / 4] = 0x00010015;  // resizable BAR, version 1, no next
        config[(ExtendedListFirst + 4) / 4] = 0x3ff0;  // supported sizes
        config[(ExtendedListFirst + 8) / 4] = (1u << 5) | (field << 8);  // one bar, current size field
        visit(Scenario{"rebar field " + std::to_string(field) + ": ", FullBuffer, {Call{config, true}}});
    }

    // Random walks: a prefix, then one to three random spaces at a random capacity.
    golden::SplitMix64 random(ResumeSeed);
    for (unsigned i = 0; i < RandomWalkScenarios; ++i) visit(WalkScenario(random, i));
}

// One configuration read and whether the C-string terminator at the text's length was zero when the reader
// was asked. The C++ formatter keeps that byte zero at every step, so the golden records true for every read;
// a facade that left a partial write there (the NeedRegister step restores the terminator) records false.
struct ReadTrace {
    Read read;
    bool terminated;
};

// The reads one call made, in order.
using CallReads = std::vector<ReadTrace>;

// Inputs of a scenario: its prefix, its capacity and each call's extended flag. Replay decodes these.
inline golden::Record EncodeInputs(const Scenario& s) {
    golden::Record record;
    record.U32(uint32_t(s.prefix.size()));
    for (char c : s.prefix) record.U8(uint8_t(c));
    record.U32(s.capacity).U32(uint32_t(s.calls.size()));
    for (const Call& call : s.calls) record.Bool(call.extended);
    return record;
}

// A scenario's record: its inputs, then the outcome (success, overflow, length, text) and every call's reads
// in order. The golden and the parity test encode through this one function, so equal records mean the same
// text, the same success and the same read sequence for every call.
inline golden::Record EncodeScenario(const Scenario& s, bool succeeded, const HwText& text,
                                     const std::vector<char>& buffer, const std::vector<CallReads>& reads) {
    golden::Record record = EncodeInputs(s);
    record.Bool(succeeded).Bool(text.overflow()).U32(text.length());
    for (unsigned i = 0; i < text.length(); ++i) record.U8(uint8_t(buffer[i]));
    // The byte just past the text is the C-string terminator a C++ caller reads; it must be zero.
    record.U8(uint8_t(buffer[text.length()]));
    for (const CallReads& callReads : reads) {
        record.U32(uint32_t(callReads.size()));
        for (const ReadTrace& trace : callReads) {
            record.U32(trace.read.offset).U32(trace.read.value).Bool(trace.terminated);
        }
    }
    return record;
}

// Decoded inputs and each call's golden reads, in the order the golden recorded them.
struct DecodedScenario {
    std::string prefix;
    unsigned capacity;
    std::vector<bool> extended;
    std::vector<CallReads> reads;
};

template <class Reader>
DecodedScenario DecodeScenario(Reader& reader) {
    DecodedScenario decoded;
    const uint32_t prefixLength = reader.U32();
    for (uint32_t i = 0; i < prefixLength; ++i) decoded.prefix.push_back(char(reader.U8()));
    decoded.capacity = reader.U32();
    const uint32_t calls = reader.U32();
    for (uint32_t i = 0; i < calls; ++i) decoded.extended.push_back(reader.Bool());
    reader.Bool();  // succeeded
    reader.Bool();  // overflow
    const uint32_t length = reader.U32();
    for (uint32_t i = 0; i < length; ++i) reader.U8();
    reader.U8();  // terminator
    for (uint32_t i = 0; i < calls; ++i) {
        CallReads callReads;
        const uint32_t count = reader.U32();
        for (uint32_t r = 0; r < count; ++r) {
            const uint16_t offset = uint16_t(reader.U32());
            const uint32_t value = reader.U32();
            const bool terminated = reader.Bool();
            callReads.push_back(ReadTrace{Read{offset, value}, terminated});
        }
        decoded.reads.push_back(callReads);
    }
    return decoded;
}

}  // namespace brook::pci_resume_corpus
