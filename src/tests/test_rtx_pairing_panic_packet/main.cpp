#include "panic_pairing_privacy.h"

#include <cassert>
#include <cstring>

namespace brook {
int DebugOverlayTryPanicSnapshot(char*, uint32_t) { return 0; }
void SerialPanicPutChar(char) {}
void SerialPanicPuts(const char*) {}
extern "C" void SerialPrintf(const char*, ...) {}
}

extern "C" int LZ4_compress_default(const char*, char*, int, int) { return 0; }

namespace {
using namespace brook;

void CheckPacket(bool privateState)
{
    constexpr uint64_t sentinel = 0x23456789abcdef01ULL;
    PanicCPURegs registers{};
    registers.rax = sentinel;
    registers.r15 = sentinel;
    registers.rip = 0xffff812345678990ULL;
    registers.cr2 = 0x1234000;
    PanicStackTrace trace{};
    trace.depth = 1;
    trace.rip[0] = registers.rip;
    PanicStackDump stack{};
    stack.length = sizeof(sentinel);
    std::memcpy(stack.data, &sentinel, sizeof(sentinel));

    PanicPreparePacket(&registers, &trace, nullptr, nullptr, nullptr, &stack, nullptr, "fixture");
    const uint8_t* packet = nullptr;
    uint32_t bytes = 0;
    assert(PanicCapturedPacket(&packet,&bytes) && bytes > sizeof(PanicHeader));
    PanicHeader wire{};
    std::memcpy(&wire, packet, sizeof(wire));
    assert(wire.version == QR_VERSION_RAW);
    bool cpu = false, rawStack = false;
    for (uint32_t pos = sizeof(PanicHeader); pos < bytes;) {
        PanicPacketHeader tlv{};
        assert(sizeof(tlv) <= bytes-pos);
        std::memcpy(&tlv,packet+pos,sizeof(tlv));
        pos += sizeof(tlv);
        assert(tlv.size <= bytes-pos);
        if (tlv.type == QR_PACKET_TYPE_CPU_REGS) {
            PanicCPURegs decoded{};
            assert(tlv.size == sizeof(decoded));
            std::memcpy(&decoded,packet+pos,sizeof(decoded));
            assert(decoded.rax == (privateState ? 0 : sentinel));
            assert(decoded.r15 == (privateState ? 0 : sentinel));
            assert(decoded.rip == registers.rip && decoded.cr2 == registers.cr2);
            cpu = true;
        } else if (tlv.type == QR_PACKET_TYPE_STACK_DUMP) {
            rawStack = true;
        }
        pos += tlv.size;
    }
    assert(cpu && rawStack != privateState);
    if (privateState) {
        for (uint32_t i = 0; i + sizeof(sentinel) <= bytes; ++i)
            assert(std::memcmp(packet+i,&sentinel,sizeof(sentinel)));
    }
}
}

int main()
{
    CheckPacket(false);
    assert(brook::g_rtxPairingWorkerLease.Arm(5));
    CheckPacket(true);
    brook::g_rtxPairingWorkerLease.Retire(5);
    CheckPacket(true);
}
