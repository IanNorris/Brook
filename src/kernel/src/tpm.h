#pragma once

#include <stdint.h>

namespace brook {

enum class TpmResult : uint8_t {
    Success, Absent, Unsupported, InvalidTable, Unadmitted, NoClock, Busy,
    Timeout, InterfaceError, InvalidResponse, DeviceError, Quiesced
};

enum class TpmTransport : uint8_t { None, Crb, Fifo, AcpiStart };

struct TpmProperty {
    uint32_t value;
    bool valid;
};

struct TpmInfo {
    TpmResult result = TpmResult::Absent;
    TpmTransport transport;
    uint32_t startMethod;
    uint64_t controlArea;
    uint32_t localityMask; // 0 means unavailable, bit 0 is the only locality this driver requests.
    uint32_t tpmRc;
    bool tpm2;
    bool tcpa;
    uint16_t tcpaPlatformClass;
    TpmProperty manufacturer, firmware1, firmware2, permanent, startupClear;
    TpmProperty lockoutCounter, maxAuthFail, lockoutInterval, lockoutRecovery;
};

struct TpmShutdownResult {
    TpmResult result;
    uint32_t tpmRc;
    TpmProperty previousLockoutCounter; // Latest successful diagnostic sample, when available.
};

// Discover firmware descriptions and install bounded locality-zero mappings.
void TpmDiscover();
TpmInfo TpmReadInfo();
TpmShutdownResult TpmShutdownClear();
const char* TpmResultName(TpmResult result);
const char* TpmTransportName(TpmTransport transport);

} // namespace brook
