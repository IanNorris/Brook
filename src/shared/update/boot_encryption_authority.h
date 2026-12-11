#pragma once

#include "payload.h"

namespace brook::boot_encryption {

inline constexpr uint8_t Domain[] = "BROOK-ENC-BOOT1";
inline constexpr uint32_t RtxNormalRole = 1;
inline constexpr unsigned RoleOffset = sizeof(Domain);
inline constexpr unsigned VersionOffset = RoleOffset + 4;
inline constexpr unsigned KernelOffset = VersionOffset + 4;
inline constexpr unsigned InitrdOffset = KernelOffset + 32;
inline constexpr unsigned SignatureOffset = InitrdOffset + 32;
inline constexpr unsigned ProofBytes = SignatureOffset + 64;

struct Authorization {
    uint32_t securityVersion = 0;
    uint32_t minimumVersion = 0;
    uint32_t role = 0;
    uint8_t signer[32]{};
    bool Authorized() const { return securityVersion != 0; }
};

// The digests are for the selected files as stored, before any expansion.
// The caller supplies build-pinned trust policy, never values from the proof.
Authorization Verify(const uint8_t* proof, BrookUpdateSize size, const uint8_t (&key)[32],
                     uint32_t minimumVersion, const uint8_t (&kernelSha)[32],
                     const uint8_t (&initrdSha)[32]);

} // namespace brook::boot_encryption
