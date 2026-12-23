// Golden replay for the last-log record format. The C++ original (lastlog_format.h) was deleted at
// the cutover (task #61), so there is no compare mode: each record of goldens/rust/lastlog_format.bin,
// captured from the C++ before it went, is replayed through the facade
// (src/kernel/src/rust_facade/LastLogFormat.h) and must come back byte for byte. The record layouts
// and the Run* functions below are the capture's own, moved here unchanged when the corpus header
// was deleted, so a replayed record is the same bytes the capture wrote.
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "GoldenWriter.h"
#include "Parity.h"
#include "Sha256.h"
#include "lastlog_format.h"
#include "rust_facade/LastLogFormat.h"

namespace brook::lastlog_format_parity {

// Output buffers are the file plus these guard bytes, all pre-filled with the sentinel, so a
// write past the file or a byte left unwritten changes the digest.
constexpr uint32_t OutputGuardBytes = 16;
constexpr uint8_t OutputSentinel = 0xa5;
// The byte just past every lent input. A reader that runs past the lent length reads it.
constexpr uint8_t InputGuard = 0x5a;

enum class CaseKind : uint8_t { Encode = 1, Decode = 2, Select = 3 };

struct EncodeInputs {
    uint64_t sequence;
    bool bootIdPresent;
    std::string bootId;  // lent NUL-terminated
    bool payloadPresent;  // false only with payloadBytes == 0
    uint32_t payloadBytes;  // as passed; the lent buffer holds min(payloadBytes, LastLogPayloadMax)
    uint64_t payloadSeed;  // the payload bytes are drawn from SplitMix64(payloadSeed)
    bool recordWholeFile;
};

struct DecodeInputs {
    bool filePresent;
    uint32_t bytes;  // the lent length
    std::vector<uint8_t> prefix;  // the first bytes of the lent buffer; the rest up to `bytes` is zero
};

struct SelectInputs {
    bool firstValid;
    uint64_t firstSequence;
    bool secondValid;
    uint64_t secondSequence;
};

inline uint32_t LentPayloadBytes(const EncodeInputs& inputs) {
    return inputs.payloadBytes < LastLogPayloadMax ? inputs.payloadBytes : LastLogPayloadMax;
}

// Record = kind, sequence, boot id (present, length, bytes), payload (present, bytes, seed),
// whole-file flag.
inline golden::Record EncodeInputsRecord(const EncodeInputs& inputs) {
    golden::Record record;
    record.U8(uint8_t(CaseKind::Encode)).U64(inputs.sequence).Bool(inputs.bootIdPresent);
    record.U32(static_cast<uint32_t>(inputs.bootId.size()));
    for (char byte : inputs.bootId) record.U8(static_cast<uint8_t>(byte));
    return record.Bool(inputs.payloadPresent).U32(inputs.payloadBytes).U64(inputs.payloadSeed)
        .Bool(inputs.recordWholeFile);
}

// Record = kind, present, lent length, prefix length, prefix bytes.
inline golden::Record DecodeInputsRecord(const DecodeInputs& inputs) {
    golden::Record record;
    record.U8(uint8_t(CaseKind::Decode)).Bool(inputs.filePresent).U32(inputs.bytes);
    record.U32(static_cast<uint32_t>(inputs.prefix.size()));
    for (uint8_t byte : inputs.prefix) record.U8(byte);
    return record;
}

inline golden::Record SelectInputsRecord(const SelectInputs& inputs) {
    golden::Record record;
    return record.U8(uint8_t(CaseKind::Select)).Bool(inputs.firstValid).U64(inputs.firstSequence)
        .Bool(inputs.secondValid).U64(inputs.secondSequence);
}

// Encode is any callable (uint8_t* file, uint64_t sequence, const char* bootId,
// const uint8_t* payload, uint32_t payloadBytes) -> bool. Every input is its own allocation of
// exactly the bytes the C++ reads, then a guard; the output is sentinel-filled with guard bytes.
template <class Encode>
golden::Record RunEncode(const EncodeInputs& inputs, Encode encode) {
    std::vector<uint8_t> file(LastLogFileBytes + OutputGuardBytes, OutputSentinel);
    const uint32_t lent = LentPayloadBytes(inputs);
    std::unique_ptr<uint8_t[]> payload(new uint8_t[lent + 1]);
    golden::SplitMix64 random(inputs.payloadSeed);
    for (uint32_t index = 0; index < lent; index++) payload[index] = static_cast<uint8_t>(random.Next());
    payload[lent] = InputGuard;
    std::unique_ptr<char[]> bootId(new char[inputs.bootId.size() + 1]);
    std::memcpy(bootId.get(), inputs.bootId.data(), inputs.bootId.size());
    bootId[inputs.bootId.size()] = '\0';
    const bool encoded = encode(file.data(), inputs.sequence, inputs.bootIdPresent ? bootId.get() : nullptr,
                                inputs.payloadPresent ? payload.get() : nullptr, inputs.payloadBytes);
    golden::Record record = EncodeInputsRecord(inputs);
    record.Bool(encoded);
    for (char digit : parity::Sha256Hex(file.data(), file.size())) record.U8(static_cast<uint8_t>(digit));
    if (inputs.recordWholeFile) {
        for (uint32_t index = 0; index < LastLogFileBytes; index++) record.U8(file[index]);
    }
    return record;
}

// Decode is any callable (const uint8_t* file, uint32_t bytes) -> LastLogRecord. The lent buffer
// is exactly `bytes` long, then a guard.
template <class Decode>
golden::Record RunDecode(const DecodeInputs& inputs, Decode decode) {
    std::vector<uint8_t> buffer(size_t{inputs.bytes} + 1, 0);
    std::memcpy(buffer.data(), inputs.prefix.data(), inputs.prefix.size());
    buffer[inputs.bytes] = InputGuard;
    const LastLogRecord decoded = decode(inputs.filePresent ? buffer.data() : nullptr, inputs.bytes);
    golden::Record record = DecodeInputsRecord(inputs);
    record.Bool(decoded.valid).U64(decoded.sequence).U32(decoded.payloadBytes).U32(decoded.payloadCrc);
    for (char byte : decoded.bootId) record.U8(static_cast<uint8_t>(byte));
    return record;
}

// Select bundles the three slot functions: newest(a, b), next(a, b), slot(sequence).
template <class Newest, class Next, class Slot>
golden::Record RunSelect(const SelectInputs& inputs, Newest newest, Next next, Slot slot) {
    LastLogRecord first{};
    first.valid = inputs.firstValid;
    first.sequence = inputs.firstSequence;
    LastLogRecord second{};
    second.valid = inputs.secondValid;
    second.sequence = inputs.secondSequence;
    golden::Record record = SelectInputsRecord(inputs);
    return record.U32(static_cast<uint32_t>(newest(first, second))).U64(next(first, second))
        .U32(slot(inputs.firstSequence)).U32(slot(inputs.secondSequence));
}

}  // namespace brook::lastlog_format_parity

using namespace brook::lastlog_format_parity;
using brook::parity::Bytes;
using brook::parity::Record;
using brook::parity::RecordReader;

namespace {

// The facade's bool must be true for every golden encode: the capture only recorded valid inputs.
bool FacadeEncode(uint8_t* file, uint64_t sequence, const char* bootId, const uint8_t* payload,
                  uint32_t payloadBytes) {
    return brook::rust_facade::LastLogEncode(file, sequence, bootId, payload, payloadBytes);
}

Record ReplayEncode(RecordReader& reader) {
    EncodeInputs inputs{};
    inputs.sequence = reader.U64();
    inputs.bootIdPresent = reader.Bool();
    const uint32_t bootIdBytes = reader.U32();
    for (uint32_t index = 0; index < bootIdBytes; index++) inputs.bootId.push_back(static_cast<char>(reader.U8()));
    inputs.payloadPresent = reader.Bool();
    inputs.payloadBytes = reader.U32();
    inputs.payloadSeed = reader.U64();
    inputs.recordWholeFile = reader.Bool();
    return RunEncode(inputs, FacadeEncode);
}

Record ReplayDecode(RecordReader& reader) {
    DecodeInputs inputs{};
    inputs.filePresent = reader.Bool();
    inputs.bytes = reader.U32();
    const uint32_t prefixBytes = reader.U32();
    for (uint32_t index = 0; index < prefixBytes; index++) inputs.prefix.push_back(reader.U8());
    return RunDecode(inputs, brook::rust_facade::LastLogDecode);
}

Record ReplaySelect(RecordReader& reader) {
    SelectInputs inputs{};
    inputs.firstValid = reader.Bool();
    inputs.firstSequence = reader.U64();
    inputs.secondValid = reader.Bool();
    inputs.secondSequence = reader.U64();
    return RunSelect(inputs, brook::rust_facade::LastLogNewest, brook::rust_facade::LastLogNextSequence,
                     brook::rust_facade::LastLogSlotFor);
}

Record Replay(const Bytes& goldenRecord) {
    RecordReader reader(goldenRecord);
    switch (static_cast<CaseKind>(reader.U8())) {
    case CaseKind::Encode: return ReplayEncode(reader);
    case CaseKind::Decode: return ReplayDecode(reader);
    case CaseKind::Select: return ReplaySelect(reader);
    }
    brook::parity::Fail("unknown case kind in the golden");
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"lastlog_format", nullptr, Replay});
}
