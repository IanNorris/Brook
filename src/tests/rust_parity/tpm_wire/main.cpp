// Parity for the read-only half of tpm_wire.h: the C++ original against the Rust port through the
// facade (src/kernel/src/rust_facade/TpmWire.h), and the facade against the golden captured from the
// C++. The four writers (PutBe, Header, MakeGet, MakeShutdown) are task #109: their golden records are
// replayed through the C++ original here so the file stays fully checked until they are ported.
//
// Every call gets its own heap copy of each buffer with a guard byte after the lent length, so a
// facade that lends one byte too many or too few changes the result instead of going unnoticed.
#include <cstdint>

#include "Parity.h"
#include "TpmWireCorpus.h"
#include "rust_facade/TpmWire.h"

using namespace brook::tpm_corpus;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

// The same read-only calls through the Rust facade.
struct FacadeImplementation {
    static uint32_t GetBe(const uint8_t* bytes, uint32_t count) { return brook::rust_facade::tpm::GetBe(bytes, count); }
    static uint64_t GetLe(const uint8_t* bytes, uint32_t count) { return brook::rust_facade::tpm::GetLe(bytes, count); }
    static bool AllowedProperty(uint32_t value) { return brook::rust_facade::tpm::AllowedProperty(value); }
    static bool AllowedCommand(const uint8_t* bytes, uint32_t size) { return brook::rust_facade::tpm::AllowedCommand(bytes, size); }
    static bool ResponseSize(const uint8_t* bytes, uint32_t& size) { return brook::rust_facade::tpm::ResponseSize(bytes, size); }
    static brook::TpmResult ParseResponse(const uint8_t* bytes, uint32_t size, const uint8_t* command, uint32_t commandSize,
                                          uint32_t& tpmRc, uint32_t& value) {
        return brook::rust_facade::tpm::ParseResponse(bytes, size, command, commandSize, tpmRc, value);
    }
    static bool FixedLocalityZero(const brook::tpm::Table& table) { return brook::rust_facade::tpm::FixedLocalityZero(table); }
    static bool ParseTpm2Prefix(const uint8_t* bytes, uint32_t length, brook::tpm::Table& table) {
        return brook::rust_facade::tpm::ParseTpm2Prefix(bytes, length, table);
    }
};

void Compare(brook::parity::ParityRun& run) {
    ForEachCase([&](const Case& c) {
        if (!IsReadOnly(c.function)) return;
        CHECK_PARITY(run, InputsRecord(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    });
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Case c = DecodeCase(reader);
    return IsReadOnly(c.function) ? RunWith<FacadeImplementation>(c, true) : Run(c);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"tpm_wire", Compare, Replay});
}
