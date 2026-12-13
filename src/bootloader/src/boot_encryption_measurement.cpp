#include "boot_encryption_measurement.h"
#include "boot_tcg2.h"
#include "crypt/crypt_prims.h"

namespace brook::bootloader {
namespace {

constexpr uint8_t AuthorityDomain[] = "BRKPCR12 authority v2";
constexpr uint8_t CapEvent[] = "brook: volume unlocked";
} // namespace

bool BootEncryptionMeasurement::Measure(EFI_BOOT_SERVICES* bs, const boot_encryption::Authorization& authority)
{
    const bool fresh = state == State::New;
    state = State::Failed;
    if (!fresh || !authority.Authorized()) { failStep = 1; return false; }
    tpm = BootTcg2Find(bs);
    if (!tpm) { failStep = 2; return false; }

    uint8_t policy[sizeof(AuthorityDomain) + 32 + 8];
    for (unsigned i = 0; i < sizeof(AuthorityDomain); ++i) policy[i] = AuthorityDomain[i];
    for (unsigned i = 0; i < 32; ++i) policy[sizeof(AuthorityDomain) + i] = authority.Signer()[i];
    BrookUpdatePut32(policy + sizeof(AuthorityDomain) + 32, authority.Role());
    BrookUpdatePut32(policy + sizeof(AuthorityDomain) + 36, authority.MinimumVersion());
    uint8_t digest[BROOK_SHA384_BYTES];
    brook_sha384(digest, policy, sizeof(policy));
    const EFI_STATUS extended = BootTcg2ExtendPcr12Status(tpm, digest, sizeof(digest));
    if (extended != EFI_SUCCESS) {
        failStep = 3;
        failStatus = extended;
        return false;
    }
    state = State::Measured;
    return true;
}

bool BootEncryptionMeasurement::CapAfterUnlock()
{
    const bool measured = state == State::Measured;
    state = State::Failed;
    if (!measured || !BootTcg2Sha256Active(tpm)) return false;
    uint8_t event[sizeof(CapEvent) - 1];
    for (unsigned i = 0; i < sizeof(event); ++i) event[i] = CapEvent[i];
    if (!BootTcg2ExtendPcr12(tpm, event, sizeof(event))) return false;
    state = State::Capped;
    return true;
}

} // namespace brook::bootloader
