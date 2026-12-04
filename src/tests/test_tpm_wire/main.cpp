#include <cassert>
#include <cstring>
#include "tpm_wire.h"

using namespace brook;
using namespace brook::tpm;

int main() {
    uint8_t shutdown[ShutdownBytes]{};
    MakeShutdown(shutdown);
    constexpr uint8_t expectedShutdown[]{0x80,1, 0,0,0,12, 0,0,1,0x45, 0,0};
    assert(std::memcmp(shutdown, expectedShutdown, sizeof(shutdown)) == 0);
    assert(AllowedCommand(shutdown, sizeof(shutdown)));

    uint8_t command[GetBytes]{};
    MakeGet(command, Property::LockoutCounter);
    constexpr uint8_t expectedGet[]{0x80,1, 0,0,0,22, 0,0,1,0x7a, 0,0,0,6, 0,0,2,0x0e, 0,0,0,1};
    assert(std::memcmp(command, expectedGet, sizeof(command)) == 0);
    for (uint32_t code = 0; code <= 0x1fff; ++code) {
        PutBe(shutdown + 6, 4, code);
        PutBe(command + 6, 4, code);
        assert(AllowedCommand(shutdown, sizeof(shutdown)) == (code == Shutdown));
        assert(AllowedCommand(command, sizeof(command)) == (code == GetCapability));
    }
    // Exercise high code bits and authorization, size, property, count and shutdown type.
    MakeShutdown(shutdown);
    MakeGet(command, Property::LockoutCounter);
    shutdown[6] = command[6] = 0x80;
    assert(!AllowedCommand(shutdown, sizeof(shutdown)));
    assert(!AllowedCommand(command, sizeof(command)));
    MakeShutdown(shutdown);
    shutdown[11] = 1;
    assert(!AllowedCommand(shutdown, sizeof(shutdown)));
    MakeShutdown(shutdown);
    shutdown[1] = 2;
    assert(!AllowedCommand(shutdown, sizeof(shutdown)));
    MakeGet(command, Property::LockoutCounter);
    assert(!AllowedCommand(command, sizeof(command) - 1));
    command[1] = 2;
    assert(!AllowedCommand(command, sizeof(command)));
    MakeGet(command, Property::LockoutCounter);
    command[5] = 21;
    assert(!AllowedCommand(command, sizeof(command)));
    MakeGet(command, Property::LockoutCounter);
    command[13] = 5;
    assert(!AllowedCommand(command, sizeof(command)));
    MakeGet(command, Property::LockoutCounter);
    command[21] = 2;
    assert(!AllowedCommand(command, sizeof(command)));
    for (uint32_t property = 0; property < 0x300; ++property) {
        MakeGet(command, Property(property));
        const bool expected = property == 0x105 || property == 0x10b || property == 0x10c ||
                              property == 0x200 || property == 0x201 ||
                              (property >= 0x20e && property <= 0x211);
        assert(AllowedCommand(command, sizeof(command)) == expected);
    }

    MakeGet(command, Property::LockoutCounter);
    uint8_t reply[PropertyBytes]{};
    Header(reply, sizeof(reply), 0);
    reply[10] = 1;
    PutBe(reply + 11, 4, CapProperties);
    PutBe(reply + 15, 4, 1);
    PutBe(reply + 19, 4, uint32_t(Property::LockoutCounter));
    PutBe(reply + 23, 4, 31);
    uint32_t rc = 0, value = 0;
    assert(ParseResponse(reply, sizeof(reply), command, rc, value) == TpmResult::Success);
    assert(rc == 0 && value == 31);
    assert(ParseResponse(reply, sizeof(reply) - 1, command, rc, value) == TpmResult::InvalidResponse);
    reply[22] = 0x0f;
    assert(ParseResponse(reply, sizeof(reply), command, rc, value) == TpmResult::InvalidResponse);
    MakeShutdown(shutdown);
    Header(reply, HeaderBytes, 0);
    assert(ParseResponse(reply, HeaderBytes, shutdown, rc, value) == TpmResult::Success);
    Header(reply, HeaderBytes, 0x100);
    assert(ParseResponse(reply, HeaderBytes, shutdown, rc, value) == TpmResult::DeviceError);
    assert(rc == 0x100);
    reply[1] = 2;
    assert(ParseResponse(reply, HeaderBytes, shutdown, rc, value) == TpmResult::InvalidResponse);

    uint8_t table[52]{};
    Table parsed{};
    table[8] = 3;   // Report the older Dell table layout, including its ACPI Start method.
    table[40] = 0;
    table[41] = 0xf0;
    table[42] = 0xaf;
    table[43] = 0xdb;
    table[48] = 2;
    assert(ParseTpm2Prefix(table, sizeof(table), parsed));
    assert(parsed.method == 2 && parsed.control == 0xdbaff000);
    assert(!FixedLocalityZero(parsed));
    assert(FixedLocalityZero({6, 0}));
    assert(FixedLocalityZero({6, LocalityZeroBase}));
    assert(FixedLocalityZero({7, LocalityZeroBase + CrbControlOffset}));
    for (uint64_t locality = 1; locality <= 4; ++locality) {
        const uint64_t other = LocalityZeroBase + locality * 4096;
        assert(!FixedLocalityZero({6, other}));
        assert(!FixedLocalityZero({7, other + CrbControlOffset}));
    }
    assert(!FixedLocalityZero({7, LocalityZeroBase}));
    assert(!FixedLocalityZero({6, 0xdead0000}));
    assert(!FixedLocalityZero({8, LocalityZeroBase + CrbControlOffset}));
    table[8] = 2;
    assert(!ParseTpm2Prefix(table, sizeof(table), parsed));
    table[8] = 4;
    assert(!ParseTpm2Prefix(table, sizeof(table) - 1, parsed));
}
