#include "SmbiosDmiCorpus.h"
#include "Parity.h"
#include "rust_facade/SmbiosDmi.h"

using namespace brook::smbios_corpus;
namespace {
struct Rust {
    static bool ParseEntry(const uint8_t* bytes, size_t size, brook::SmbiosEntry& out) { return brook::rust_facade::SmbiosParseEntry(bytes, size, out); }
    static bool ParseTable(const uint8_t* bytes, size_t size, uint16_t count, brook::DmiInfo& out) { return brook::rust_facade::SmbiosParseTable(bytes, size, count, out); }
    static bool Field(const char* value, const char* expected) { return brook::rust_facade::DmiFieldIs(value, expected); }
    static bool Revision(const char* value, uint32_t& revision) { return brook::rust_facade::DmiDellBiosRevision(value, revision); }
};
// Recompute the entry checksums exactly as Entry() does.
void RepairEntry(Buffer& bytes, bool newer) {
    if (newer) { Checksum(bytes, 0, bytes.size(), 5); return; }
    Checksum(bytes, 0x10, 0x0f, 0x15);
    Checksum(bytes, 0, bytes.size(), 4);
}
void Compare(brook::parity::ParityRun& run) {
    auto check = [&](const Case& c) { CHECK_PARITY(run, Inputs(c), Run<Cpp>(c), Run<Rust>(c)); };
    Edges(check);
    // Live-only entry points with valid checksums. A zero table address or a table length of 3 returns false
    // but keeps the decoded fields; an entry length of 3 is refused before decoding. The golden capture
    // includes none of these.
    for (bool newer : {false, true}) {
        const size_t addressStart = newer ? 0x10 : 0x18, addressEnd = newer ? 0x18 : 0x1c;
        const size_t lengthField = newer ? 6 : 5;
        Case zeroAddress; zeroAddress.function = Function::Entry; zeroAddress.bytes = Entry(newer);
        for (size_t i = addressStart; i < addressEnd; ++i) zeroAddress.bytes[i] = 0;
        RepairEntry(zeroAddress.bytes, newer);
        check(zeroAddress);
        Case shortLength; shortLength.function = Function::Entry; shortLength.bytes = Entry(newer);
        shortLength.bytes[lengthField] = 3;
        RepairEntry(shortLength.bytes, newer);
        check(shortLength);
        const size_t tableLengthStart = newer ? 0x0c : 0x16, tableLengthEnd = newer ? 0x10 : 0x18;
        Case shortTable; shortTable.function = Function::Entry; shortTable.bytes = Entry(newer);
        for (size_t i = tableLengthStart; i < tableLengthEnd; ++i) shortTable.bytes[i] = 0;
        shortTable.bytes[tableLengthStart] = 3;
        RepairEntry(shortTable.bytes, newer);
        check(shortTable);
    }
    brook::golden::SplitMix64 random(CorpusSeed + 1);
    const auto count = brook::parity::CaseCount();
    for (uint64_t i = 0; i < count; ++i) {
        if (i % 4 == 3) {
            // One changed byte in an entry point; the checksums are repaired half the time.
            const bool newer = random.NextBelow(2) == 1;
            Case entry; entry.function = Function::Entry; entry.bytes = Entry(newer);
            const size_t at = size_t(random.NextBelow(entry.bytes.size()));
            entry.bytes[at] ^= uint8_t(1 + random.NextBelow(255));
            if (random.NextBelow(2) == 0) RepairEntry(entry.bytes, newer);
            check(entry);
        } else {
            check(RandomTable(random));
        }
    }
}
Buffer ReadBuffer(brook::parity::RecordReader& reader) {
    const uint32_t length = reader.U32();
    if (length > brook::SmbiosTableMaxBytes + 1 || length > reader.Remaining()) brook::parity::Fail("bad SMBIOS golden buffer size");
    Buffer bytes(length);
    for (auto& byte : bytes) byte = reader.U8();
    return bytes;
}
Record Replay(const brook::parity::Bytes& bytes) {
    brook::parity::RecordReader reader(bytes);
    Case c;
    const uint8_t function = reader.U8();
    if (function > uint8_t(Function::Revision)) brook::parity::Fail("unknown SMBIOS golden function");
    c.function = Function(function);
    c.absent = reader.Bool(); c.expectedAbsent = reader.Bool();
    const uint32_t count = reader.U32();
    if (count > UINT16_MAX) brook::parity::Fail("bad SMBIOS structure count");
    c.count = uint16_t(count);
    c.bytes = ReadBuffer(reader);
    const auto value = ReadBuffer(reader); c.value.assign(value.begin(), value.end());
    const auto expected = ReadBuffer(reader); c.expected.assign(expected.begin(), expected.end());
    return Run<Rust>(c);
}
} // namespace
int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"smbios_dmi", Compare, Replay});
}
