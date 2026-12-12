#pragma once
#include "session_lock_policy.h"

namespace brook {
struct InputEvent;
struct SessionLockView {
    LockCredential credential;
    LockResult result;
    uint32_t entered, retryMs;
    uint64_t revision;
    bool locked;
};
#if defined(BROOK_HOST_TEST) && !defined(BROOK_HOST_PAIRING_DESKTOP_TEST)
inline bool SessionLockEnabled() { return false; }
inline bool SessionLocked() { return false; }
inline uint64_t SessionLockInputCutoff() { return 0; }
inline uint64_t SessionLockCaptureEpoch() { return 0; }
inline bool SessionLockBegin() { return false; }
inline SessionLockView SessionLockRead() { return {}; }
inline void SessionLockTick() {}
inline void SessionLockSeatEvent(const InputEvent&, bool) {}
inline bool SessionLockOperatorUnlock() { return false; }
#else
void SessionLockConfigure();
bool SessionLockEnabled();
bool SessionLocked();
uint64_t SessionLockInputCutoff();
uint64_t SessionLockCaptureEpoch();
bool SessionLockBegin();
SessionLockView SessionLockRead();
void SessionLockTick();
void SessionLockSeatEvent(const InputEvent& event, bool local);
bool SessionLockOperatorUnlock();
#endif
} // namespace brook
