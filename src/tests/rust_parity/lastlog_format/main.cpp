// Parity for the last-log record format: the C++ original (lastlog_format.h) against the Rust port
// through its facade (src/kernel/src/rust_facade/LastLogFormat.h), and the facade against the
// golden captured from C++. Every input is its own allocation of exactly the bytes the C++ reads,
// followed by a guard byte; every output is the whole file plus guard bytes, sentinel-filled
// before the call and hashed whole after it, so a byte written past the file, or left unwritten,
// or written by a refused encode, changes the record (LastLogFormatCorpus.h).
#include <cstdint>

#include "LastLogFormatCorpus.h"
#include "Parity.h"
#include "lastlog_format.h"
#include "rust_facade/LastLogFormat.h"

using namespace brook::lastlog_format_parity;
using brook::parity::Bytes;
using brook::parity::Record;
using brook::parity::RecordReader;

namespace {

// The original returns void and never fails; the facade's bool must be true for every input here.
bool CppEncode(uint8_t* file, uint64_t sequence, const char* bootId, const uint8_t* payload, uint32_t payloadBytes) {
    brook::LastLogEncode(file, sequence, bootId, payload, payloadBytes);
    return true;
}

bool FacadeEncode(uint8_t* file, uint64_t sequence, const char* bootId, const uint8_t* payload,
                  uint32_t payloadBytes) {
    return brook::rust_facade::LastLogEncode(file, sequence, bootId, payload, payloadBytes);
}

Record CppSelect(const SelectInputs& inputs) {
    return RunSelect(inputs, brook::LastLogNewest, brook::LastLogNextSequence, brook::LastLogSlotFor);
}

Record FacadeSelect(const SelectInputs& inputs) {
    return RunSelect(inputs, brook::rust_facade::LastLogNewest, brook::rust_facade::LastLogNextSequence,
                     brook::rust_facade::LastLogSlotFor);
}

void Compare(brook::parity::ParityRun& run) {
    const uint64_t cases = brook::parity::CaseCount();
    ForEachEncodeCase(cases, [&](const EncodeInputs& inputs) {
        CHECK_PARITY(run, EncodeInputsRecord(inputs), RunEncode(inputs, CppEncode), RunEncode(inputs, FacadeEncode));
    });
    // The decode corpus is built with the C++ encoder in both modes, so it never depends on Rust.
    ForEachDecodeCase(cases, CppEncode, [&](const DecodeInputs& inputs) {
        CHECK_PARITY(run, DecodeInputsRecord(inputs), RunDecode(inputs, brook::LastLogDecode),
                     RunDecode(inputs, brook::rust_facade::LastLogDecode));
    });
    ForEachSelectCase(cases, [&](const SelectInputs& inputs) {
        CHECK_PARITY(run, SelectInputsRecord(inputs), CppSelect(inputs), FacadeSelect(inputs));
    });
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
    return FacadeSelect(inputs);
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
    return brook::parity::Main(argc, argv, {"lastlog_format", Compare, Replay});
}
