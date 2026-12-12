#include <array>
#include <cassert>
#include <cstring>
#include <type_traits>
#undef NULL
#include "boot_encryption_measurement.h"
#include "fixture.h"
#include "../../third_party/monocypher/monocypher-ed25519.h"

namespace {
using brook::bootloader::BootEncryptionMeasurement;
using namespace brook::boot_encryption;

static_assert(!std::is_copy_constructible_v<BootEncryptionMeasurement>);
static_assert(!std::is_move_constructible_v<BootEncryptionMeasurement>);

Authorization SignedAuthority(uint8_t seedByte, uint32_t version, uint32_t floor, uint32_t role = 1)
{
    uint8_t seed[32]{seedByte}, secret[64], pub[32];
    crypto_ed25519_key_pair(secret, pub, seed);
    uint8_t kernelSha[32]{1}, initrdSha[32]{2}, proof[152]{};
    std::memcpy(proof, "BROOK-ENC-BOOT1", 16);
    BrookUpdatePut32(proof + 16, role);
    BrookUpdatePut32(proof + 20, version);
    std::memcpy(proof + 24, kernelSha, 32);
    std::memcpy(proof + 56, initrdSha, 32);
    crypto_ed25519_sign(proof + 88, secret, proof, 88);
    return Verify(proof, sizeof(proof), pub, floor, kernelSha, initrdSha);
}

struct Fixture : Tcg2Fixture {
    using Data = std::array<uint8_t, 48>;
    Fixture() : Tcg2Fixture{} { AttachTcg2Fixture(this); }
};

Fixture::Data MeasureOnce(const Authorization& authority)
{
    Fixture fw;
    BootEncryptionMeasurement step;
    assert(step.Measure(&fw.bs, authority));
    assert(fw.extended == 1 && fw.size == sizeof(fw.data));
    assert(step.CanUnlock() && !step.CanHandoff());
    Fixture::Data data{};
    std::memcpy(data.data(), fw.data, sizeof(fw.data));
    return data;
}
} // namespace

int main()
{
    const auto authority = SignedAuthority(1, 5, 5);
    const Fixture::Data expected{
        0x7a, 0x22, 0x4b, 0xa9, 0x96, 0xfe, 0x8b, 0x83, 0xae, 0x0b, 0xd9, 0xb2,
        0x55, 0xca, 0x96, 0x60, 0x5f, 0x71, 0xa4, 0xdd, 0x13, 0x3d, 0xa4, 0xa7,
        0x89, 0xf2, 0x8e, 0x89, 0x74, 0xba, 0x32, 0x97, 0xa2, 0x1c, 0x9d, 0x0d,
        0xb8, 0x1c, 0x02, 0xca, 0xee, 0xdf, 0x63, 0xcd, 0x0f, 0x9b, 0xb4, 0x0a,
    };
    assert(MeasureOnce(authority) == expected);
    assert(MeasureOnce(SignedAuthority(1, 6, 5)) == expected);
    assert(MeasureOnce(SignedAuthority(1, 6, 6)) != expected);
    assert(MeasureOnce(SignedAuthority(2, 5, 5)) != expected);
    {
        Fixture fw;
        BootEncryptionMeasurement step;
        assert(!step.Measure(&fw.bs, SignedAuthority(1, 5, 5, 2)));
        assert(!step.Measure(&fw.bs, authority));
        assert(!step.CapAfterUnlock() && !step.CanUnlock() && !step.CanHandoff());
        assert(fw.located == 0 && fw.extended == 0);
    }
    {
        Fixture fw;
        fw.locateResult = EFI_NOT_FOUND;
        BootEncryptionMeasurement missing;
        assert(!missing.Measure(&fw.bs, authority));
        fw.locateResult = EFI_SUCCESS;
        fw.present = FALSE;
        BootEncryptionMeasurement absent;
        assert(!absent.Measure(&fw.bs, authority));
        fw.present = TRUE;
        fw.legacyLogOnly = true;
        BootEncryptionMeasurement oldLog;
        assert(!oldLog.Measure(&fw.bs, authority));
        fw.legacyLogOnly = false;
        fw.banks = 4; // SHA-384 without SHA-256
        BootEncryptionMeasurement wrongBank;
        assert(!wrongBank.Measure(&fw.bs, authority));
        assert(fw.extended == 0);
    }
    for (EFI_STATUS ambiguous : {EFI_VOLUME_FULL, EFI_DEVICE_ERROR, EFI_WARN_BUFFER_TOO_SMALL}) {
        Fixture fw;
        fw.extendResult = ambiguous;
        BootEncryptionMeasurement badMeasure;
        assert(!badMeasure.Measure(&fw.bs, authority));
        assert(!badMeasure.Measure(&fw.bs, authority) && !badMeasure.CapAfterUnlock());
        assert(!badMeasure.CanUnlock() && !badMeasure.CanHandoff() && fw.extended == 1);

        fw.extendResult = EFI_SUCCESS;
        BootEncryptionMeasurement badCap;
        assert(badCap.Measure(&fw.bs, authority));
        fw.extendResult = ambiguous;
        assert(!badCap.CapAfterUnlock());
        assert(!badCap.CapAfterUnlock() && !badCap.Measure(&fw.bs, authority));
        assert(!badCap.CanUnlock() && !badCap.CanHandoff() && fw.extended == 3);
    }
    {
        Fixture fw;
        BootEncryptionMeasurement step;
        assert(step.Measure(&fw.bs, authority));
        fw.banks = 0;
        assert(!step.CapAfterUnlock() && !step.CanHandoff() && fw.extended == 1);
    }
    {
        Fixture fw;
        BootEncryptionMeasurement step;
        assert(step.Measure(&fw.bs, authority));
        assert(step.CapAfterUnlock());
        constexpr char cap[] = "brook: volume unlocked";
        assert(fw.extended == 2 && fw.size == sizeof(cap) - 1);
        assert(std::memcmp(fw.data, cap, sizeof(cap) - 1) == 0);
        assert(!step.CanUnlock() && step.CanHandoff());
        assert(!step.CapAfterUnlock() && !step.CanHandoff() && fw.extended == 2);
    }
}
