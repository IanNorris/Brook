#pragma once

#include "../../shared/update/signed_boot_pair.h"

namespace brook::install_boot {

struct RunningPairBytes {
    const uint8_t* data = nullptr;
    size_t size = 0;
};

struct RunningPairFile {
    Slot slot{};
    RunningPairBytes manifest, kernel, initrd;
};

struct RunningKernelLayout {
    uint64_t textStart, textEnd, readOnlyStart, readOnlyEnd;
    uint64_t writableStart, imageEnd, entry;
};

struct RunningPairEvidence {
    RunningKernelLayout kernel{};
    uint64_t physicalBase = 0, physicalBytes = 0, rawInitrdBytes = 0;
    uint8_t rawInitrdSha[32]{};
};

enum class RunningPageMatch : uint8_t { Unmapped, Different, Equal };
enum class RunningPairMatch : uint8_t {
    Unavailable, BadManifest, WrongManifest, BadPayload, BadCapsule,
    ScratchRequired, UnsupportedElf, BadMapping, DifferentImage, MatchedProjection
};

struct RunningPairVerdict {
    RunningPairMatch match;
    uint8_t manifestId[32]{};
};

// A projection cannot distinguish signed releases with identical immutable
// kernel spans and raw initrd. An error on the other slot is also inconclusive.
inline Slot UniqueGenericRunningPair(RunningPairVerdict a, RunningPairVerdict b)
{
    if (a.match == RunningPairMatch::MatchedProjection && b.match == RunningPairMatch::DifferentImage)
        return Slot::A;
    if (b.match == RunningPairMatch::MatchedProjection && a.match == RunningPairMatch::DifferentImage)
        return Slot::B;
    return {};
}

#if defined(BROOK_GENERIC_INSTALL)
void CaptureGenericRunningKernel(uint64_t physicalBase, uint64_t pages);

// Caller supplies its compiled public pin and an expected manifest from the
// currently verified slot. Supply resident kernel buffers kept immutable
// through both slot checks. Scratch is optional for raw initrds and must be
// resident and separate from the input buffers for LZ4.
// This check conveys neither a boot-slot handoff nor write/confirm authority.
RunningPairVerdict VerifyGenericRunningPair(const RunningPairFile& file,
                                           const uint8_t (&key)[32],
                                           const uint8_t (&expectedManifest)[32],
                                           uint8_t* scratch, size_t scratchBytes);
#endif

} // namespace brook::install_boot
