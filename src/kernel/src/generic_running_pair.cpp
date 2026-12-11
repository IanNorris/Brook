#include "generic_running_pair_verify.h"

#include "debug_bridge_v3.h"
#include "memory/virtual_memory.h"

extern "C" {
void KernelMain(brook::BootProtocol*);
extern uint8_t __text_start[], __text_end[], __kernel_ro_start[], __kernel_ro_end[];
extern uint8_t __kernel_writable_start[], __kernel_end[];
}

namespace brook::install_boot {
namespace {
RunningPairEvidence bootEvidence;
}

void CaptureGenericRunningKernel(uint64_t physicalBase, uint64_t pages)
{
    if (bootEvidence.physicalBase || pages > RunningKernelSpanMax / RunningPageBytes) return;
    RunningPairEvidence candidate{};
    candidate.kernel = {
        reinterpret_cast<uintptr_t>(__text_start), reinterpret_cast<uintptr_t>(__text_end),
        reinterpret_cast<uintptr_t>(__kernel_ro_start), reinterpret_cast<uintptr_t>(__kernel_ro_end),
        reinterpret_cast<uintptr_t>(__kernel_writable_start), reinterpret_cast<uintptr_t>(__kernel_end),
        reinterpret_cast<uintptr_t>(KernelMain),
    };
    candidate.physicalBase = physicalBase;
    candidate.physicalBytes = pages * RunningPageBytes;
    if (RunningKernelBounds(candidate)) bootEvidence = candidate;
}

RunningPairVerdict VerifyGenericRunningPair(const RunningPairFile& file,
                                           const uint8_t (&key)[32],
                                           const uint8_t (&expectedManifest)[32],
                                           uint8_t* scratch, size_t scratchBytes)
{
    RunningPairEvidence evidence{};
    // The pre-mount digest is published after capturing the loader allocation.
    if (!DebugBridgeV3MeasuredInitrd(evidence.rawInitrdSha, evidence.rawInitrdBytes))
        return {RunningPairMatch::Unavailable};
    evidence.kernel = bootEvidence.kernel;
    evidence.physicalBase = bootEvidence.physicalBase;
    evidence.physicalBytes = bootEvidence.physicalBytes;
    return VerifyRunningPairProjection(file, key, expectedManifest, evidence, scratch, scratchBytes,
        [](uint64_t address, uint64_t physical, const uint8_t* expected, size_t bytes) {
            bool equal = false;
            if (!VmmCompareBootKernelPage(address, physical, expected, bytes, equal))
                return RunningPageMatch::Unmapped;
            return equal ? RunningPageMatch::Equal : RunningPageMatch::Different;
        });
}
}
