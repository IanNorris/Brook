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
void Compare(brook::parity::ParityRun& run) {
    auto check = [&](const Case& c) { CHECK_PARITY(run, Inputs(c), Run<Cpp>(c), Run<Rust>(c)); };
    Edges(check);
    brook::golden::SplitMix64 random(CorpusSeed + 1);
    const auto count = brook::parity::CaseCount();
    for (uint64_t i = 0; i < count; ++i) check(RandomTable(random));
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
