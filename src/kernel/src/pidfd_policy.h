#pragma once
// pidfd_policy.h -- the pure argument rules of the pidfd syscalls, host-tested.
#include <stdint.h>

namespace brook {

// O_NONBLOCK and O_EXCL as pidfd_open spells them (PIDFD_NONBLOCK, PIDFD_THREAD).
inline constexpr uint32_t PidfdNonblock = 0x800;
inline constexpr uint32_t PidfdThread = 0x80;

// pidfd_open: a positive id and no flags beyond the two above.
inline bool PidfdOpenArgumentsValid(int32_t pid, uint32_t flags)
{
    return pid > 0 && !(flags & ~(PidfdNonblock | PidfdThread));
}

// pidfd_send_signal with caller-supplied siginfo (as rt_sigqueueinfo): to another
// thread group only a user-queued code may be sent, never SI_USER-style (>= 0)
// or SI_TKILL (-6), so a process cannot forge a kernel-originated signal.
inline bool PidfdSiginfoAllowed(int32_t siCode, bool sameThreadGroup)
{
    constexpr int32_t SiTkill = -6;
    return sameThreadGroup || (siCode < 0 && siCode != SiTkill);
}

} // namespace brook
