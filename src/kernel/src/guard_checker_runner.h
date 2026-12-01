#pragma once
#include <stdint.h>
#include "panic_snapshot.h"
namespace brook {
struct Device;
// Check-only boot: never grants mount or write authority.
bool GuardCheckerStart(Device* device);
#if defined(BROOK_SSD_AUTO_RECOVERY)
struct GuardRecoverySlotState {
    uint64_t sequence, newestGeneration, generations[3];
    uint32_t starts[3];
    bool profileRejected[3];
    uint8_t selectorDigests[3][32];
};
// Read-only snapshot of the independently admitted recovery ESP.
int GuardRecoverySlotStatus(GuardRecoverySlotState& out);

#endif
#if defined(BROOK_SSD_GUARDED_DESKTOP) || defined(BROOK_HOST_TEST)
int GuardedDesktopCheckGuardIdentity(const uint8_t (&digest)[32]);
#endif
#if defined(BROOK_SSD_GUARDED_DESKTOP)
bool GuardedDesktopBridgeEnabled();
bool GuardedDesktopCatalogConfirmReady();
struct FatPrivateMount;
FatPrivateMount* GuardedDesktopCatalogMount();
void GuardPrepareCheckedSlotShutdown();
void GuardRecordCheckedSlotShutdown();
#if defined(BROOK_SSD_AUTO_RECOVERY)
struct AcShutdownRecord;
bool GuardCheckedAcShutdownPrior(AcShutdownRecord& out);
bool GuardRecordCheckedAcShutdown(const char (&bootId)[33]);
#endif
#endif
#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_GUARDED_DESKTOP)
void GuardTestPrepareDesktopHome();
#endif
}
