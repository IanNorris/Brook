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

struct TpmCrbSnapshot {
    bool valid = false;
    uint32_t localState = 0, localStatus = 0, status = 0, start = 0, request = 0;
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
    TpmCrbSnapshot initialCrb;
};

struct TpmShutdownResult {
    TpmResult result;
    uint32_t tpmRc;
    TpmProperty previousLockoutCounter; // Latest successful diagnostic sample, when available.
    TpmCrbSnapshot finalCrb;
};

// Discover firmware descriptions and install bounded locality-zero mappings.
void TpmDiscover();
void TpmReplayBootDiscovery(const char* boot);
TpmInfo TpmReadInfo();
// Read the info (GetCapability only) and print one klog line: the per-boot
// lockout-counter sample. "reason" names the caller (boot, console).
void TpmLogInfo(const char* reason);
TpmShutdownResult TpmShutdownClear();
TpmTransport TpmDiscoveredTransport();
#if defined(BROOK_TPM_SEAL)
// Seal path (BRKVOL1 TPM slots). QEMU test kernels arm it once with the
// `tpm-seal` boot flag; production kernels arm it only around a loader
// pre-seal or slot prune and disarm it after. Unarmed, TpmSealTransact
// refuses everything.
void TpmSealArm();
void TpmSealDisarm();
TpmResult TpmSealTransact(const uint8_t* command, uint32_t count, uint8_t* response, uint32_t capacity,
                          uint32_t& responseBytes);
#endif
const char* TpmResultName(TpmResult result);
const char* TpmTransportName(TpmTransport transport);

} // namespace brook
