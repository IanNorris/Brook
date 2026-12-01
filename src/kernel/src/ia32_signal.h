#pragma once

#include "ia32_tls.h"

namespace brook {

struct Ia32NativeBases {
    uint64_t fs, gs;
};

// A native ucontext may request a CS32 return only when it is the frame
// published for this task's compatibility fault. The x86-64 ABI reserves
// ucontext's FS/GS fields, so segment state stays in the kernel.
struct Ia32FaultSignal {
    uint64_t ucontext;
    Ia32Selectors selectors;
    Ia32NativeBases interruptedBases;
    GdtEntry fsDescriptor, gsDescriptor;
};

bool Ia32CaptureFaultSignal(const Process& proc, Ia32FaultSignal& signal);
void Ia32EnterFaultHandler(Process& proc, const Ia32FaultSignal& signal);
bool Ia32FaultSignalTlsValid(const Process& proc);
void Ia32RestoreFaultSignal(Process& proc);

}
