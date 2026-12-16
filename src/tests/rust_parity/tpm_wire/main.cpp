// Parity for tpm_wire.h: the C++ original against the Rust port through the facade
// (src/kernel/src/rust_facade/TpmWire.h), and the facade against the golden captured from the C++.
// Readers (task #55) and the four writers (PutBe, Header, MakeGet, MakeShutdown; task #109).
//
// Every call gets its own heap copy of each buffer with a guard byte after the lent length, so a
// facade that lends one byte too many or too few changes the result instead of going unnoticed. A
// writer's buffer starts at a sentinel and is recorded after the call; a refused call or an overrun
// of its guard byte adds a marker byte the golden never has. The facade's refusals (null buffer) are
// in test_tpm_wire_boundary, as the C++ original never fails and parity has no failing case.
#include <cstdint>

#include "Parity.h"
#include "TpmWireCorpus.h"
#include "rust_facade/TpmWire.h"

using namespace brook::tpm_corpus;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

// The same calls through the Rust facade.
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
    static bool PutBe(uint8_t* bytes, uint32_t count, uint32_t value) { return brook::rust_facade::tpm::PutBe(bytes, count, value); }
    static bool Header(uint8_t* bytes, uint32_t size, uint32_t code) { return brook::rust_facade::tpm::Header(bytes, size, code); }
    static bool MakeGet(uint8_t* bytes, brook::tpm::Property property) {
        return brook::rust_facade::tpm::MakeGet(*reinterpret_cast<uint8_t (*)[brook::tpm::GetBytes]>(bytes), property);
    }
    static bool MakeShutdown(uint8_t* bytes) {
        return brook::rust_facade::tpm::MakeShutdown(*reinterpret_cast<uint8_t (*)[brook::tpm::ShutdownBytes]>(bytes));
    }
};

void Compare(brook::parity::ParityRun& run) {
    ForEachCase([&](const Case& c) {
        CHECK_PARITY(run, InputsRecord(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    });
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Case c = DecodeCase(reader);
    return RunWith<FacadeImplementation>(c, true);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"tpm_wire", Compare, Replay});
}
