// Parity for tpm_wire.h: the C++ original against the Rust port through the facade
// (src/kernel/src/rust_facade/TpmWire.h), and the facade against the golden captured from the C++.
// Readers (task #55) and the four writers (PutBe, Header, MakeGet, MakeShutdown; task #109).
//
// Every call gets its own heap copy of each buffer with a guard byte after the lent length, so a
// facade that lends one byte too many or too few changes the result instead of going unnoticed. A
// writer's buffer starts at a sentinel and is recorded after the call; a refused call or an overrun
// of its guard byte adds a marker byte the golden never has. The facade's refusals (null buffer) are
// in test_tpm_wire_boundary, as the C++ original never fails and parity has no failing case.
#include <array>
#include <cstdint>

#include "Parity.h"
#include "TpmWireCorpus.h"
#include "rust_facade/TpmWire.h"

using namespace brook::tpm_corpus;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

namespace tpm = brook::tpm;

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

// The fixed capture is independent of the live comparison budget. Generate
// ordinary local wire values and complete synthetic command/response buffers;
// nothing is sent to a device. One budget draw produces exactly one call.
constexpr uint64_t LiveSeed = 0x74706d6c69766531ULL; // "tpmlive1"
constexpr std::array<Property, 9> LiveProperties{
    Property::Manufacturer, Property::Firmware1, Property::Firmware2,
    Property::Permanent, Property::StartupClear, Property::LockoutCounter,
    Property::MaxAuthFail, Property::LockoutInterval, Property::LockoutRecovery};

Case LiveCase(brook::golden::SplitMix64& random, uint64_t index) {
    Case c{};
    c.function = Function(index % 12);
    const Property property = LiveProperties[random.NextBelow(LiveProperties.size())];
    const bool alternate = random.NextBelow(2) == 0;
    switch (c.function) {
    case Function::GetBe:
    case Function::GetLe:
        c.count = uint32_t(random.NextBelow(c.function == Function::GetBe ? 5 : 9));
        c.a.resize(c.count);
        for (auto& byte : c.a) byte = uint8_t(random.NextU32());
        break;
    case Function::PutBe:
        c.count = uint32_t(random.NextBelow(5));
        c.value = random.NextU32();
        break;
    case Function::AllowedProperty:
        c.value = alternate ? uint32_t(property) : 0x100u + uint32_t(random.NextBelow(0x130));
        break;
    case Function::AllowedCommand:
        c.a = alternate ? ShutdownCommand() : GetCommand(property);
        c.size = uint32_t(c.a.size());
        break;
    case Function::Header:
        c.size = alternate ? tpm::GetBytes : tpm::ShutdownBytes;
        c.code = alternate ? tpm::GetCapability : tpm::Shutdown;
        break;
    case Function::MakeGet:
        c.value = uint32_t(property);
        break;
    case Function::MakeShutdown:
        break;
    case Function::ResponseSize: {
        const uint32_t size = alternate ? tpm::HeaderBytes : tpm::PropertyBytes;
        const uint8_t moreData = uint8_t(random.NextBelow(2));
        const uint32_t value = random.NextU32();
        c.a = Response(size, 0, size, moreData, 6, 1, uint32_t(property), value);
        break;
    }
    case Function::ParseResponse: {
        const bool shutdown = alternate;
        c.b = shutdown ? ShutdownCommand() : GetCommand(property);
        constexpr std::array<uint32_t, 4> ReturnCodes{0, 1, 0x100, 0x101};
        const uint32_t code = ReturnCodes[random.NextBelow(ReturnCodes.size())];
        c.size = shutdown || code != 0 ? tpm::HeaderBytes : tpm::PropertyBytes;
        const uint8_t moreData = uint8_t(random.NextBelow(2));
        const uint32_t value = random.NextU32();
        c.a = Response(c.size, code, c.size, moreData, 6, 1, uint32_t(property), value);
        break;
    }
    case Function::FixedLocalityZero:
    case Function::ParseTpm2Prefix: {
        constexpr std::array<uint32_t, 4> Methods{2, 5, 6, 7};
        const uint32_t method = Methods[random.NextBelow(Methods.size())];
        const uint64_t control = 0xfed40000ULL + 0x40u * random.NextBelow(16);
        if (c.function == Function::FixedLocalityZero) {
            c.method = method;
            c.control = control;
        } else {
            c.a = Tpm2Prefix(uint8_t(3 + random.NextBelow(3)), method, control);
            c.size = uint32_t(c.a.size());
        }
        break;
    }
    }
    return c;
}

void Compare(brook::parity::ParityRun& run) {
    ForEachCase([&](const Case& c) {
        CHECK_PARITY(run, InputsRecord(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    });
    brook::golden::SplitMix64 random(LiveSeed);
    const uint64_t count = brook::parity::CaseCount();
    for (uint64_t index = 0; index < count; ++index) {
        const Case c = LiveCase(random, index);
        CHECK_PARITY(run, InputsRecord(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    }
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
