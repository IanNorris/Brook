#include "boot_encryption_authority.h"
#include "../../third_party/monocypher/monocypher-ed25519.h"

namespace brook::boot_encryption {

Authorization Verify(const uint8_t* proof, BrookUpdateSize size, const uint8_t (&key)[32],
                     uint32_t minimumVersion, const uint8_t (&kernelSha)[32],
                     const uint8_t (&initrdSha)[32])
{
    static_assert(sizeof(Domain) == sizeof(HandoffDomain));
    if (!proof || (size != ProofBytes && size != HandoffProofBytes) || !minimumVersion ||
        BrookUpdateGet32(proof + RoleOffset) != RtxNormalRole)
        return {};
    const bool handoff = size == HandoffProofBytes;
    if (!BrookUpdateEqual(proof, handoff ? HandoffDomain : Domain, sizeof(Domain))) return {};
    const unsigned shift = handoff ? 4 : 0;
    const uint32_t flags = handoff ? BrookUpdateGet32(proof + KernelOffset) : 0;
    const uint32_t version = BrookUpdateGet32(proof + VersionOffset);
    if (version < minimumVersion || (flags & ~VolumeKeyHandoffV1) ||
        !BrookUpdateEqual(proof + KernelOffset + shift, kernelSha, sizeof(kernelSha)) ||
        !BrookUpdateEqual(proof + InitrdOffset + shift, initrdSha, sizeof(initrdSha)) ||
        crypto_ed25519_check_strict(proof + SignatureOffset + shift, key, proof, SignatureOffset + shift) != 0)
        return {};
    Authorization authorized;
    authorized.securityVersion = version;
    authorized.minimumVersion = minimumVersion;
    authorized.role = RtxNormalRole;
    authorized.flags = flags;
    for (unsigned i = 0; i < sizeof(key); ++i) authorized.signer[i] = key[i];
    return authorized;
}

} // namespace brook::boot_encryption
