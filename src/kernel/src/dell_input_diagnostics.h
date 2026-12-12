#pragma once

#include <stdint.h>
#include "ps2_aux_reset.h"

namespace brook {
enum class Ps2AuxInitPath : uint8_t { Module, Direct };
enum class Ps2AuxInitStage : uint8_t { NotRun, NoController, ResetFailed, IrqReady };
struct Ps2AuxReply {
    bool present{};
    uint8_t value{};
};
template<class WaitWrite,class Write,class WaitRead,class Read>
Ps2AuxReply Ps2AuxObservedCommand(uint8_t command,WaitWrite waitWrite,Write write,WaitRead waitRead,Read read) {
    waitWrite();write(0x64,0xd4);
    waitWrite();write(0x60,command);
    const bool present=waitRead();
    return {present,read()}; // Preserve the legacy read even after timeout.
}
struct Ps2AuxInitSnapshot {
    Ps2AuxInitStage stage{};
    uint8_t controllerStatus{}, configWritten{}, packetBytes{}, protocolId{};
    Ps2AuxReply configBefore{}, configAfter{}, reporting{};
    Ps2AuxReply wheelAck{}, wheelId{}, explorerAck{}, explorerId{};
    Ps2AuxResetOutcome reset{};
    const char* synaptics="not attempted";
    uint8_t rawValid{}, raw[7][3]{}, modeRequested{}, modeReadback{};
    bool absolute{}, registered{}, wheelQueried{}, explorerQueried{};
};
struct Ps2AuxCounters {
    uint64_t irq{}, empty{}, bytes{}, otherStatus{}, packets{}, syncRejects{}, overflow{};
    uint64_t queued{}, queueFull{}, seatDelivered{};
};
struct Ps2AuxSnapshot {
    Ps2AuxInitSnapshot module{}, direct{};
    Ps2AuxCounters counts{};
};

enum class DellXhciHandoff : uint8_t {
    None, Normal, NormalFailed, SkipInvalid, SkipNoLegacy, SkipNeedsOwnership,
    SkipSmi, SkipReady, SkipMemoryDisabled, DiscoveryFailed
};
struct DellXhciSnapshot {
    DellXhciHandoff handoff{};
    uint8_t bus{}, device{}, function{};
    uint32_t legacy{}, ownership=0xffffffffu, control=0xffffffffu;
    bool driving{};
};

constexpr bool DellXhciSkipMarker(const char* bytes,int length) {
    return length==2 && bytes && bytes[0]=='1' && bytes[1]=='\n';
}

bool DellNormalInputDiagnostics();
void DellInputDiagnosticsConfigure();
Ps2AuxSnapshot MouseAuxSnapshot();
uint64_t MouseAuxRevision();
void MouseAuxSeatDelivered(const struct InputDevice* device);
extern "C" bool DellXhciSkipLegacyHandoff();
extern "C" void DellXhciRecordHandoff(unsigned index,const DellXhciSnapshot* snapshot);
} // namespace brook
