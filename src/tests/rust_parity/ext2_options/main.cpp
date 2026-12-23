// Golden replay for Ext2ParseBounded. The C++ original was deleted at the cutover (task #60), so
// there is no compare mode: each record of goldens/rust/ext2_options.bin, captured from the C++
// before it went, is replayed through the facade (src/kernel/src/rust_facade/Ext2Options.h) into
// Rust, and must come back byte for byte. Each call gets a real heap buffer holding the text
// followed by a guard digit that is not part of the lent length, so a facade that passes a wrong
// length (or reads until a NUL) changes the result instead of going unnoticed.
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

#include "Parity.h"
#include "rust_facade/Ext2Options.h"

using brook::parity::Bytes;
using brook::parity::Record;

namespace {

// A digit, so reading one byte too many turns "1" into "17": a different, still valid number.
constexpr char GuardByte = '7';

// Record layout of the golden (fields little-endian, as golden::Record writes them): text length,
// the text bytes, low, high, fallback, then the result.
Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    std::string text;
    const uint32_t length = reader.U32();
    for (uint32_t position = 0; position < length; position++) text.push_back(static_cast<char>(reader.U8()));
    const uint32_t low = reader.U32();
    const uint32_t high = reader.U32();
    const uint32_t fallback = reader.U32();

    // The text in its own allocation of exactly length + 1 bytes, guard last; no NUL anywhere.
    std::unique_ptr<char[]> buffer(new char[text.size() + 1]);
    std::memcpy(buffer.get(), text.data(), text.size());
    buffer[text.size()] = GuardByte;
    const uint32_t result = brook::rust_facade::Ext2ParseBounded(buffer.get(), length, low, high, fallback);

    Record record;
    record.U32(length);
    for (char byte : text) record.U8(static_cast<uint8_t>(byte));
    return record.U32(low).U32(high).U32(fallback).U32(result);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ext2_options", nullptr, Replay});
}
