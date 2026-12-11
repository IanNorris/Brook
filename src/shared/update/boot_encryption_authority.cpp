#include "boot_encryption_authority.h"
#include "../../third_party/monocypher/monocypher-ed25519.h"

namespace brook::boot_encryption {

Authorization Verify(const uint8_t* proof, BrookUpdateSize size, const uint8_t (&key)[32],
                     uint32_t minimumVersion, const uint8_t (&kernelSha)[32],
                     const uint8_t (&initrdSha)[32])
{
    if (!proof || size != ProofBytes || !minimumVersion ||
        !BrookUpdateEqual(proof, Domain, sizeof(Domain)) ||
        BrookUpdateGet32(proof + RoleOffset) != RtxNormalRole)
        return {};
    const uint32_t version = BrookUpdateGet32(proof + VersionOffset);
    if (version < minimumVersion ||
        !BrookUpdateEqual(proof + KernelOffset, kernelSha, sizeof(kernelSha)) ||
        !BrookUpdateEqual(proof + InitrdOffset, initrdSha, sizeof(initrdSha)) ||
        crypto_ed25519_check_strict(proof + SignatureOffset, key, proof, SignatureOffset) != 0)
        return {};
    Authorization authorized;
    authorized.securityVersion = version;
    authorized.minimumVersion = minimumVersion;
    authorized.role = RtxNormalRole;
    for (unsigned i = 0; i < sizeof(key); ++i) authorized.signer[i] = key[i];
    return authorized;
}

} // namespace brook::boot_encryption
