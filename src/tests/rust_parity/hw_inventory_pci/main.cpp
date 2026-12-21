// Parity for HwFormatPciFunction (hw_inventory_format.h, task #121): the C++ template against the Rust
// replay through the facade (src/kernel/src/rust_facade/HwInventoryFormat.h), over every configuration space
// of HwInventoryPciCorpus.h and the worst case. A record holds the inputs, whether the call succeeded, the
// text and every configuration read in order (offset and value), so equal records mean the same text AND the
// same ordered list of reads. The reads the C++ made are the only reads: a snapshot of the space would fail.
//
// Replay runs the facade over the golden hw_inventory_pci.bin: each read answers with the value the golden
// recorded for its offset, so a read sequence that differs from the golden's shows as a different record.
//
// The worst case must make exactly PciReadTranscriptCapacity reads (the bound is tight), and the facade must
// succeed on it: that proves the transcript holds every read one call can make.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <map>
#include <vector>

#include "HwInventoryPciCorpus.h"
#include "Parity.h"
#include "rust_facade/HwInventoryFormat.h"

using namespace brook::pci_corpus;
using brook::parity::Bytes;
using brook::parity::Record;
using brook::parity::RecordReader;

namespace {

Record Inputs(const Case& c) {
    Record inputs;
    inputs.Bool(c.extended).U32(c.capacity);
    return inputs;
}

// The C++ template over a case's space; every read it makes is recorded with its value.
Record RunCpp(const Case& c) {
    std::vector<char> buffer(c.capacity + 1);
    std::vector<Read> reads;
    brook::HwText text(buffer.data(), c.capacity);
    brook::HwFormatPciFunction(text, FunctionBus, FunctionDevice, FunctionNumber, [&](uint16_t offset) {
        const uint32_t value = c.config[offset / 4];
        reads.push_back(Read{offset, value});
        return value;
    }, c.extended);
    return EncodeCase(c, true, text, buffer, reads);
}

// The facade over a reader that answers each offset with valueOf(offset), recording every read it gets.
template <class ValueOf>
Record RunFacade(const Case& c, ValueOf valueOf) {
    std::vector<char> buffer(c.capacity + 1);
    std::vector<Read> reads;
    brook::HwText text(buffer.data(), c.capacity);
    const bool succeeded = brook::rust_facade::HwFormatPciFunction(text, FunctionBus, FunctionDevice, FunctionNumber, [&](uint16_t offset) {
        const uint32_t value = valueOf(offset);
        reads.push_back(Read{offset, value});
        return value;
    }, c.extended);
    return EncodeCase(c, succeeded, text, buffer, reads);
}

// The number of reads the C++ template makes over a case's space.
size_t CountCppReads(const Case& c) {
    size_t count = 0;
    std::vector<char> buffer(c.capacity + 1);
    brook::HwText text(buffer.data(), c.capacity);
    brook::HwFormatPciFunction(text, FunctionBus, FunctionDevice, FunctionNumber, [&](uint16_t offset) {
        ++count;
        return c.config[offset / 4];
    }, c.extended);
    return count;
}

// Independent live corpus. The frozen capture still calls ForEachPciCase and
// WorstCaseCase only. These are fully initialized configuration-space models;
// select aligned capability locations with enough room for every payload.
constexpr uint64_t LiveSeed = 0x7063696c69766531ULL; // "pcilive1"
constexpr uint16_t CapListStart = 0x40;
constexpr uint16_t CapListStride = 0x18;
constexpr uint16_t CapListTerminal = 0xfc;
constexpr uint16_t ExtendedStart = 0x100;
constexpr uint16_t ExtendedStride = 0x40;
constexpr uint16_t ExtendedTerminal = 0xffc;
constexpr uint32_t CapabilityPresent = 1u << 20;

void PopulateCapability(Config& config, uint16_t offset, uint16_t next, brook::golden::SplitMix64& random) {
    constexpr std::array<uint8_t, 5> CapabilityIds{0x01, 0x05, 0x0d, 0x10, 0x11};
    const uint8_t id = CapabilityIds[random.NextBelow(CapabilityIds.size())];
    uint32_t flags = random.NextU32() & 0xffffu;
    if (id == 0x10) {
        constexpr std::array<uint8_t, 5> PcieTypes{0, 1, 4, 5, 9};
        flags = 2u | (uint32_t(PcieTypes[random.NextBelow(PcieTypes.size())]) << 4);
    } else if (id == 0x11) {
        flags = uint32_t(random.NextBelow(32)) | 0x8000u;
    }
    config[offset / 4] = (flags << 16) | (uint32_t(next) << 8) | id;
    for (unsigned word = 1; word <= 4; ++word) config[offset / 4 + word] = random.NextU32();
    if (id == 0x11) {
        // Table and pending-bit array locations in a modeled BAR.
        const uint32_t tableOffset = random.NextU32() & 0x0000fff8u;
        const uint32_t tableBar = uint32_t(random.NextBelow(6));
        const uint32_t pbaOffset = random.NextU32() & 0x0000fff8u;
        const uint32_t pbaBar = uint32_t(random.NextBelow(6));
        config[(offset + 4) / 4] = tableOffset | tableBar;
        config[(offset + 8) / 4] = pbaOffset | pbaBar;
    }
}

void PopulateExtendedCapability(Config& config, uint16_t offset, uint16_t next, brook::golden::SplitMix64& random) {
    constexpr std::array<uint16_t, 6> ExtendedIds{0x000b, 0x000d, 0x0010, 0x0015, 0x0023, 0x0024};
    const uint16_t id = ExtendedIds[random.NextBelow(ExtendedIds.size())];
    config[offset / 4] = (uint32_t(next) << 20) | (1u << 16) | id;
    for (unsigned word = 1; word <= 11; ++word) config[offset / 4 + word] = random.NextU32();
    if (id == 0x0015 || id == 0x0024) {
        const uint32_t entries = 1u + uint32_t(random.NextBelow(6));
        for (uint32_t entry = 0; entry < entries; ++entry) {
            config[(offset + 4 + 8 * entry) / 4] = 0x000003f0u;
            config[(offset + 8 + 8 * entry) / 4] = entry | (uint32_t(random.NextBelow(10)) << 8) | (entries << 5);
        }
    }
}

Case LiveCase(brook::golden::SplitMix64& random, uint64_t index) {
    Case c{};
    Config& config = c.config;
    const unsigned header = unsigned(index % 3);
    constexpr std::array<uint32_t, 3> ClassCodes{0x03000000u, 0x06040000u, 0x06070000u};
    config[0] = (uint32_t(random.NextBelow(0xfffe) + 1) << 16) | 0x1234u;
    config[0x04 / 4] = CapabilityPresent | 7u;
    config[0x08 / 4] = ClassCodes[header] | uint32_t(random.NextBelow(256));
    config[0x0c / 4] = (header << 16) | (index % 2 == 0 ? 0x00800000u : 0u);
    config[0x10 / 4] = 0xe0000000u | (random.NextU32() & 0x0ffff000u);
    if (header == 0) {
        config[0x14 / 4] = (random.NextU32() & 0x0000ff00u) | 1u;
        config[0x18 / 4] = 0xf000000cu;
        config[0x1c / 4] = uint32_t(random.NextBelow(4));
        config[0x2c / 4] = random.NextU32();
    } else if (header == 1) {
        config[0x14 / 4] = 0x1001u;
        config[0x18 / 4] = 0x00030100u;
        config[0x1c / 4] = 0x0000f101u;
        config[0x20 / 4] = 0xf700f600u;
        config[0x24 / 4] = 0xf1f1e001u;
        config[0x28 / 4] = uint32_t(random.NextBelow(4));
        config[0x2c / 4] = config[0x28 / 4];
    } else {
        config[0x18 / 4] = 0x00030100u;
    }
    config[0x3c / 4] = 0x0100u | uint32_t(random.NextBelow(256));

    std::array<uint16_t, 8> caps{};
    for (unsigned i = 0; i < caps.size(); ++i) caps[i] = CapListStart + CapListStride * i;
    for (unsigned i = caps.size() - 1; i > 0; --i) std::swap(caps[i], caps[random.NextBelow(i + 1)]);
    // Most configurations have short lists; sample the longer walks as well,
    // without repeatedly paying the expensive worst-case replay cost.
    const bool longWalk = index % 16 == 0;
    const unsigned count = 1u + unsigned(random.NextBelow(longWalk ? caps.size() : 3));
    const bool loop = index % 256 == 0;
    const bool extendedLoop = index % 1024 == 0;
    const bool terminal = !loop && index % 4 == 0;
    config[(header == 2 ? 0x14 : 0x34) / 4] = caps[0];
    for (unsigned i = 0; i < count; ++i) {
        const uint16_t next = i + 1 < count ? caps[i + 1] : loop ? caps[0] : terminal ? CapListTerminal : 0;
        PopulateCapability(config, caps[i], next, random);
    }
    if (terminal) config[CapListTerminal / 4] = 0x27; // terminal name-only capability

    // Keep the extended walk optional, starting at its specified first header.
    // Payload-bearing slots are spaced apart; the final dword is name-only.
    std::array<uint16_t, 8> extended{};
    extended[0] = ExtendedStart;
    const unsigned extendedCount = 1u + unsigned(random.NextBelow(longWalk ? extended.size() : 2));
    constexpr unsigned ExtendedSlots = (ExtendedTerminal - ExtendedStart) / ExtendedStride;
    for (unsigned i = 1; i < extendedCount; ++i) {
        unsigned slot = 1u + unsigned(random.NextBelow(ExtendedSlots));
        while (std::find(extended.begin(), extended.begin() + i, uint16_t(ExtendedStart + slot * ExtendedStride)) != extended.begin() + i) {
            slot = slot % ExtendedSlots + 1;
        }
        extended[i] = uint16_t(ExtendedStart + slot * ExtendedStride);
    }
    for (unsigned i = 0; i < extendedCount; ++i) {
        const uint16_t next = i + 1 < extendedCount ? extended[i + 1] : extendedLoop ? extended[0] : terminal ? ExtendedTerminal : 0;
        PopulateExtendedCapability(config, extended[i], next, random);
    }
    if (terminal) config[ExtendedTerminal / 4] = 0x0001beefu;
    c.extended = (index / ClassCodes.size()) % 3 != 1;
    constexpr std::array<unsigned, 8> Capacities{0, 1, 17, 64, 256, 1024, FullBuffer, FullBuffer};
    c.capacity = Capacities[random.NextBelow(Capacities.size())];
    return c;
}

void Compare(brook::parity::ParityRun& run) {
    ForEachPciCase([&](const Case& c) {
        CHECK_PARITY(run, Inputs(c), RunCpp(c), RunFacade(c, [&](uint16_t offset) { return c.config[offset / 4]; }));
    });
    const Case worst = WorstCaseCase();
    // The capacity is proven against the C++ worst case: it makes exactly that many reads, and the facade
    // holds them all (it would return false otherwise).
    assert(CountCppReads(worst) == brook::rust_facade::PciReadTranscriptCapacity);
    CHECK_PARITY(run, Inputs(worst), RunCpp(worst), RunFacade(worst, [&](uint16_t offset) { return worst.config[offset / 4]; }));
    brook::golden::SplitMix64 random(LiveSeed);
    const uint64_t count = brook::parity::CaseCount();
    for (uint64_t index = 0; index < count; ++index) {
        const Case c = LiveCase(random, index);
        CHECK_PARITY(run, Inputs(c), RunCpp(c), RunFacade(c, [&](uint16_t offset) { return c.config[offset / 4]; }));
    }
}

Record Replay(const Bytes& goldenRecord) {
    RecordReader reader(goldenRecord);
    const DecodedCase decoded = DecodeCase(reader);
    std::map<uint16_t, uint32_t> golden;
    for (const Read& read : decoded.reads) golden.emplace(read.offset, read.value);
    Case replayed{Config{}, decoded.extended, decoded.capacity};
    return RunFacade(replayed, [&](uint16_t offset) {
        const auto found = golden.find(offset);
        return found == golden.end() ? uint32_t{0} : found->second;
    });
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"hw_inventory_pci", Compare, Replay});
}
