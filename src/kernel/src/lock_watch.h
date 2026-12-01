#pragma once
#include <stdint.h>

namespace brook {

enum class LockWatchKind : uint8_t { Spin, IrqSpin, Mutex, Serial, Scheduler };

#if defined(__BROOK_KERNEL__) && !defined(BROOK_HOST_TEST)
extern bool g_lockWatchEnabled;
void LockWatchAcquireRecord(const void* lock, LockWatchKind kind);
void LockWatchReleaseRecord(const void* lock);
void LockWatchEnable();
void LockWatchReport();

inline void LockWatchAcquire(const void* lock, LockWatchKind kind)
{
    if (__atomic_load_n(&g_lockWatchEnabled, __ATOMIC_RELAXED))
        LockWatchAcquireRecord(lock, kind);
}

inline void LockWatchRelease(const void* lock)
{
    if (__atomic_load_n(&g_lockWatchEnabled, __ATOMIC_RELAXED))
        LockWatchReleaseRecord(lock);
}
#else
inline void LockWatchAcquire(const void*, LockWatchKind) {}
inline void LockWatchRelease(const void*) {}
#endif

} // namespace brook
