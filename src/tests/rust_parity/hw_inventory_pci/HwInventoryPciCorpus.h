#pragma once
// Corpus for HwFormatPciFunction (hw_inventory_format.h, task #121): the configuration spaces the golden
// hw_inventory_pci.bin was captured from (the capture program is gone since #61) and the replay test
// (src/tests/rust_parity/hw_inventory_pci/main.cpp) decodes. A space is 1024 configuration words; a reader
// answers each dword offset from it and nothing else, so a case is fully described by its words.
//
// The golden hw_inventory_pci.bin records these spaces in a fixed order (the capture program was deleted in #61);
// the replay decodes each record, so the corpus generators are no longer needed here.
#include <array>
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "hw_inventory_format.h"

namespace brook::pci_corpus {

constexpr uint64_t CorpusSeed = 0x6877696e76656e74ULL;  // "hwinvent"
constexpr unsigned RandomCases = 64;
constexpr unsigned ConfigWords = 1024;
constexpr unsigned FullBuffer = 16384;
constexpr uint8_t FunctionBus = 0x2a;
constexpr uint8_t FunctionDevice = 0x1f;
constexpr uint8_t FunctionNumber = 7;

using Config = std::array<uint32_t, ConfigWords>;

struct Case {
    Config config;
    bool extended;
    unsigned capacity;
};

// One configuration read the formatter made: the offset asked for and the value the reader gave.
struct Read {
    uint16_t offset;
    uint32_t value;
};

// A case's record, shared by the capture and the parity test: its inputs, whether the call reported
// success, the text the writer left and every read in order. A reader's answer is the value the golden
// holds for that read, so replay can check the sequence of offsets as well as the text.
inline golden::Record EncodeCase(const Case& c, bool succeeded, const HwText& text, const std::vector<char>& buffer,
                                 const std::vector<Read>& reads) {
    golden::Record record;
    record.Bool(c.extended).U32(c.capacity).Bool(succeeded).Bool(text.overflow()).U32(text.length());
    for (unsigned i = 0; i < text.length(); ++i) record.U8(uint8_t(buffer[i]));
    record.U32(uint32_t(reads.size()));
    for (const Read& read : reads) record.U32(read.offset).U32(read.value);
    return record;
}

// The inputs a golden record starts with, and the reads it holds. Replay answers each read with the value
// the golden recorded for that offset (0 for an offset the golden never read, which then differs).
struct DecodedCase {
    bool extended;
    unsigned capacity;
    std::vector<Read> reads;
};

template <class Reader>
DecodedCase DecodeCase(Reader& reader) {
    DecodedCase decoded;
    decoded.extended = reader.Bool();
    decoded.capacity = reader.U32();
    reader.Bool();  // succeeded
    reader.Bool();  // overflow
    const uint32_t length = reader.U32();
    for (uint32_t i = 0; i < length; ++i) reader.U8();
    const uint32_t count = reader.U32();
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t offset = uint16_t(reader.U32());
        decoded.reads.push_back(Read{offset, reader.U32()});
    }
    return decoded;
}

}  // namespace brook::pci_corpus
