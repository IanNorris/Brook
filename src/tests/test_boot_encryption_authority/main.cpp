#include "../../shared/update/boot_encryption_authority.h"
#include "../../third_party/monocypher/monocypher-ed25519.h"

#include <cassert>
#include <cstring>

namespace {
using brook::boot_encryption::Verify;

struct TestSigner {
    uint8_t secret[64], pub[32];
    explicit TestSigner(uint8_t discriminator) {
        uint8_t seed[32]{discriminator};
        crypto_ed25519_key_pair(secret, pub, seed);
    }
};

void MakeProof(uint8_t* bytes, const TestSigner& signer, uint32_t role, uint32_t version,
               const uint8_t (&kernelSha)[32], const uint8_t (&initrdSha)[32])
{
    // Keep the fixture offsets independent of the verifier.
    std::memcpy(bytes, "BROOK-ENC-BOOT1", 16);
    BrookUpdatePut32(bytes + 16, role);
    BrookUpdatePut32(bytes + 20, version);
    std::memcpy(bytes + 24, kernelSha, 32);
    std::memcpy(bytes + 56, initrdSha, 32);
    crypto_ed25519_sign(bytes + 88, signer.secret, bytes, 88);
}
}

int main()
{
    const TestSigner release{1}, foreign{2};
    const uint8_t kernel[] = "stored kernel", initrd[] = "stored initrd";
    const uint8_t otherKernel[] = "other stored kernel", otherInitrd[] = "other stored initrd";
    uint8_t kernelSha[32], initrdSha[32], otherKernelSha[32], otherInitrdSha[32];
    BrookUpdateHash(kernel, sizeof(kernel), kernelSha);
    BrookUpdateHash(initrd, sizeof(initrd), initrdSha);
    BrookUpdateHash(otherKernel, sizeof(otherKernel), otherKernelSha);
    BrookUpdateHash(otherInitrd, sizeof(otherInitrd), otherInitrdSha);
    static constexpr unsigned proofBytes = 152;
    uint8_t proof[proofBytes + 1]{};
    auto check = [&](unsigned bytes = 152) { // proofBytes (GCC: no local in a default argument)
        return Verify(proof, bytes, release.pub, 5, kernelSha, initrdSha);
    };

    MakeProof(proof, release, 1, 5, kernelSha, initrdSha);
    const auto authorized = check();
    assert(authorized.Authorized() && authorized.SecurityVersion() == 5);
    assert(!authorized.AllowsVolumeKeyHandoff());
    assert(authorized.Role() == 1 && authorized.MinimumVersion() == 5);
    assert(std::memcmp(authorized.Signer(), release.pub, sizeof(release.pub)) == 0);
    assert(!check(0).Authorized());
    assert(!check(proofBytes - 1).Authorized());
    assert(!check(proofBytes + 1).Authorized());
    assert(!Verify(nullptr, proofBytes, release.pub, 5, kernelSha, initrdSha).Authorized());
    assert(!Verify(proof, proofBytes, release.pub, 0, kernelSha, initrdSha).Authorized());
    assert(!Verify(proof, proofBytes, release.pub, 5, otherKernelSha, initrdSha).Authorized());
    assert(!Verify(proof, proofBytes, release.pub, 5, kernelSha, otherInitrdSha).Authorized());
    assert(!Verify(proof, proofBytes, release.pub, 5, initrdSha, kernelSha).Authorized());
    proof[20] = 6;
    assert(!check().Authorized());

    MakeProof(proof, release, 1, 6, kernelSha, initrdSha);
    assert(check().Authorized() && check().SecurityVersion() == 6);
    proof[0] ^= 1;
    assert(!check().Authorized());
    MakeProof(proof, release, 1, 4, kernelSha, initrdSha);
    assert(!check().Authorized());
    MakeProof(proof, release, 2, 5, kernelSha, initrdSha);
    assert(!check().Authorized());
    MakeProof(proof, foreign, 1, 5, kernelSha, initrdSha);
    const auto locked = check();
    assert(!locked.Authorized() && locked.Role() == 0 && locked.MinimumVersion() == 0);
    const uint8_t zeroSigner[32]{};
    assert(std::memcmp(locked.Signer(), zeroSigner, sizeof(zeroSigner)) == 0);

    uint8_t v2[156]{};
    std::memcpy(v2, "BROOK-ENC-BOOT2", 16);
    BrookUpdatePut32(v2 + 16, 1);
    BrookUpdatePut32(v2 + 20, 5);
    BrookUpdatePut32(v2 + 24, 1);
    std::memcpy(v2 + 28, kernelSha, 32);
    std::memcpy(v2 + 60, initrdSha, 32);
    crypto_ed25519_sign(v2 + 92, release.secret, v2, 92);
    assert(Verify(v2, sizeof(v2), release.pub, 5, kernelSha, initrdSha).AllowsVolumeKeyHandoff());
    assert(!Verify(v2, sizeof(v2), release.pub, 5, otherKernelSha, initrdSha).Authorized());
    assert(!Verify(v2, sizeof(v2), release.pub, 5, kernelSha, otherInitrdSha).Authorized());
    BrookUpdatePut32(v2 + 24, 3);
    crypto_ed25519_sign(v2 + 92, release.secret, v2, 92);
    assert(!Verify(v2, sizeof(v2), release.pub, 5, kernelSha, initrdSha).Authorized());
    BrookUpdatePut32(v2 + 24, 0);
    crypto_ed25519_sign(v2 + 92, release.secret, v2, 92);
    const auto v2Locked = Verify(v2, sizeof(v2), release.pub, 5, kernelSha, initrdSha);
    assert(v2Locked.Authorized() && !v2Locked.AllowsVolumeKeyHandoff());
}
