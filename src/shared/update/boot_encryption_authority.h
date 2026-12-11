#pragma once

#include "payload.h"

namespace brook::boot_encryption {

inline constexpr uint8_t Domain[] = "BROOK-ENC-BOOT1";
inline constexpr uint8_t HandoffDomain[] = "BROOK-ENC-BOOT2";
inline constexpr uint32_t RtxNormalRole = 1;
inline constexpr uint32_t VolumeKeyHandoffV1 = 1;
inline constexpr unsigned RoleOffset = sizeof(Domain);
inline constexpr unsigned VersionOffset = RoleOffset + 4;
inline constexpr unsigned KernelOffset = VersionOffset + 4;
inline constexpr unsigned InitrdOffset = KernelOffset + 32;
inline constexpr unsigned SignatureOffset = InitrdOffset + 32;
inline constexpr unsigned ProofBytes = SignatureOffset + 64;
inline constexpr unsigned HandoffProofBytes = ProofBytes + 4;

class Authorization {
public:
    bool Authorized() const { return securityVersion != 0; }
    uint32_t SecurityVersion() const { return securityVersion; }
    uint32_t MinimumVersion() const { return minimumVersion; }
    uint32_t Role() const { return role; }
    bool AllowsVolumeKeyHandoff() const { return Authorized() && (flags & VolumeKeyHandoffV1); }
    const uint8_t (&Signer() const)[32] { return signer; }

private:
    uint32_t securityVersion = 0;
    uint32_t minimumVersion = 0;
    uint32_t role = 0;
    uint32_t flags = 0;
    uint8_t signer[32]{};

    friend Authorization Verify(const uint8_t*, BrookUpdateSize, const uint8_t (&)[32],
                                uint32_t, const uint8_t (&)[32], const uint8_t (&)[32]);
};

// The digests are for the selected files as stored, before any expansion.
// The caller supplies build-pinned trust policy, never values from the proof.
Authorization Verify(const uint8_t* proof, BrookUpdateSize size, const uint8_t (&key)[32],
                     uint32_t minimumVersion, const uint8_t (&kernelSha)[32],
                     const uint8_t (&initrdSha)[32]);

} // namespace brook::boot_encryption
