#pragma once

#include "panic_qr.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "rtx_pairing_worker_lease.h"
#endif

namespace brook {

inline bool PanicPairingProtectRawState()
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    // Dismiss and worker retirement do not prove that all stack/register
    // remnants have been overwritten. Retain the restriction for this boot.
    return g_rtxPairingWorkerLease.SensitiveHistory();
#else
    return false;
#endif
}

inline PanicCPURegs PanicPairingRedactedRegisters(const PanicCPURegs& source)
{
    PanicCPURegs result{};
    result.rip = source.rip;
    result.rsp = source.rsp;
    result.rbp = source.rbp;
    result.rflags = source.rflags;
    result.cr0 = source.cr0;
    result.cr2 = source.cr2;
    result.cr3 = source.cr3;
    result.cr4 = source.cr4;
    result.cs = source.cs;
    result.ds = source.ds;
    result.ss = source.ss;
    result.es = source.es;
    result.fs = source.fs;
    result.gs = source.gs;
    return result;
}

} // namespace brook
