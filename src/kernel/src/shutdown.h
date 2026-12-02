#pragma once
#include <stdint.h>
#include "restart_prompt.h"
namespace brook {
// One coordinator for the desktop and opted-in VM lifecycle channel.
void ShutdownConfigure(); // boot-only validated firmware + explicit fw_cfg opt-in
struct ShutdownPowerCapabilities {
    bool gracefulQuiescence,reset,powerOff;
    const char *resetMethod,*powerOffMethod,*resetReason,*powerOffReason;
};
ShutdownPowerCapabilities ShutdownGetPowerCapabilities();
void ShutdownStart();
enum class AcPowerSource : uint8_t { Unknown, Online, Offline };
struct ShutdownAcStatus {
    AcPowerSource source;
    bool enabled, ready, requested;
    uint64_t sampleAgeMs;
};
// The platform AC driver publishes a new sample once per second. Reports
// must come from the kernel and be independent of USB/network availability.
void ShutdownReportAcSource(AcPowerSource source);
ShutdownAcStatus ShutdownGetAcStatus();
// Request/result identities are retained until reboot. Caller binds the boot.
void ShutdownCommand(const char* id,const char* verb,char state[24],int* error);
void ShutdownBridgeCommand(const char* id,const char* verb,char state[24],int* error);
void ShutdownDesktopRequest(bool restart);
void ShutdownRestartFromPowerMenu();
struct ShutdownRestartStatus {
    RestartReason reason;
    RestartDecision decision;
    uint32_t remainingSeconds;
    uint32_t token;
    bool pending, automatic;
    bool trialChoice;
    char previousBuild[48];
};
ShutdownRestartStatus ShutdownRestartPromptStatus(const char* requestId = nullptr);
void ShutdownRestartPromptChoose(uint32_t token, bool restart, bool keepTrial = false);
void ShutdownRestartPending(RestartReason reason);
void ShutdownRestartPendingNow();
void ShutdownDesktopCancel();
void ShutdownDesktopForceApps();
// Explicit escalation of already-prompted, still-open app windows.
bool ShutdownCanForceApps(const char* requestId=nullptr);
bool ShutdownCanForceRestart(const char* requestId);
const char* ShutdownDesktopStatus();
// After a failed checked shutdown: the explicit retry of the final sync and
// the forced power transitions the desktop may offer.
struct ShutdownFailureActions { bool failed, retry, forcePowerOff, forceRestart; };
ShutdownFailureActions ShutdownDesktopFailureActions();
void ShutdownDesktopRetry();
void ShutdownDesktopForcePowerOff();
void ShutdownDesktopForceRestart();
// Increments on every transition to Failed (the compositor surfaces it).
uint32_t ShutdownFailureGeneration();
// True after the current shutdown is clean and the machine has no soft-off method.
bool ShutdownReadyForManualPowerOff();
const char* ShutdownRequestStatus(const char* requestId);
// The current request (any phase but finished/cancelled/rejected; Failed included), for
// the bridge verbs that act without knowing its ID (active, cancel_active, force_active).
bool ShutdownActiveRequest(char id[33],bool* restart=nullptr);
// Processes still holding the current request in closing/services, for the
// bridge reply. A request that is not current reports count 0 and its stage.
struct ShutdownBlocker { uint16_t pid; bool window, service; char name[32]; };
struct ShutdownBlockerReport {
    char stage[16];            // windows|waiting|grace|sigterm|sigkill|services|cleanup|none
    uint32_t count;            // total blocking processes (entries holds the first few)
    uint32_t listed;
    uint64_t nextSignalMs;     // until the next SIGTERM/SIGKILL (0: none pending)
    ShutdownBlocker entries[4];
    char status[192];          // same text as ShutdownRequestStatus, copied under lock
};
void ShutdownRequestBlockers(const char* requestId, ShutdownBlockerReport* out);
void ShutdownCompositorPoll();
bool ShutdownLaunchAllowed();
}
