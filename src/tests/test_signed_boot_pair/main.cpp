#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

#include "../../shared/update/signed_boot_pair.h"

namespace {
using namespace brook::install_boot;
using Manifest = std::array<uint8_t, PairManifestBytes>;

#include "python_fixture.inc"

struct Fixture {
    uint8_t publicKey[32]{};
    uint8_t secretKey[64]{};
    std::array<uint8_t, 128> kernel{};
    std::array<uint8_t, 512> initrd{};
    uint8_t inventory[32]{};

    Fixture() {
        // This deterministic seed is public test data, shared with the Python test.
        uint8_t seed[32];
        for (size_t i = 0; i < sizeof(seed); ++i) seed[i] = static_cast<uint8_t>(i);
        crypto_ed25519_key_pair(secretKey, publicKey, seed);
        constexpr uint8_t ident[]{0x7f, 'E', 'L', 'F', 2, 1, 1};
        std::copy(std::begin(ident), std::end(ident), kernel.begin());
        BrookUpdatePut32(kernel.data() + 16, 2 | (62u << 16));
        BrookUpdatePut32(kernel.data() + 20, 1);
        constexpr uint64_t base = 0xffffffff80000000ULL;
        BrookUpdatePut64(kernel.data() + 24, base + 120);
        BrookUpdatePut64(kernel.data() + 32, 64);
        BrookUpdatePut32(kernel.data() + 52, 64 | (56u << 16));
        kernel[56] = 1;
        BrookUpdatePut32(kernel.data() + 64, 1);
        BrookUpdatePut32(kernel.data() + 68, 1);
        BrookUpdatePut64(kernel.data() + 80, base);
        BrookUpdatePut64(kernel.data() + 96, kernel.size());
        BrookUpdatePut64(kernel.data() + 104, kernel.size());
        initrd[510] = 0x55;
        initrd[511] = 0xaa;
        constexpr char source[] = "brook-test-inventory\n";
        BrookUpdateHash(reinterpret_cast<const uint8_t*>(source), sizeof(source) - 1, inventory);
    }

    void Sign(Manifest& manifest, bool pairDomain = true) const {
        constexpr char otherDomain[] = "BROOK-BOOT-COMPRESSION-V1";
        uint8_t message[PairHeaderBytes + sizeof(otherDomain) + sizeof(PairSignDomain)]{};
        const size_t domainBytes = pairDomain ? sizeof(PairSignDomain) : sizeof(otherDomain);
        std::memcpy(message, pairDomain ? PairSignDomain : otherDomain, domainBytes);
        std::copy_n(manifest.begin(), PairHeaderBytes, message + domainBytes);
        crypto_ed25519_sign(manifest.data() + PairHeaderBytes, secretKey, message,
                            domainBytes + PairHeaderBytes);
    }

    Manifest Create(PairRole role) const {
        Manifest manifest{};
        std::copy_n(PairMagic, sizeof(PairMagic) - 1, manifest.begin());
        BrookUpdatePut32(manifest.data() + 8, static_cast<uint32_t>(role));
        BrookUpdatePut64(manifest.data() + 16, kernel.size());
        BrookUpdatePut64(manifest.data() + 24, initrd.size());
        BrookUpdateHash(kernel.data(), kernel.size(), manifest.data() + 32);
        BrookUpdateHash(initrd.data(), initrd.size(), manifest.data() + 64);
        if (role == PairRole::Normal) std::copy_n(inventory, sizeof(inventory), manifest.data() + 96);
        Sign(manifest);
        return manifest;
    }

    ManifestError Read(const Manifest& manifest, Slot slot, VerifiedPair& out) const {
        return VerifiedPair::Read(manifest.data(), manifest.size(), slot, publicKey, out);
    }

    PayloadError Payloads(const VerifiedPair& pair) const {
        return pair.Verify(kernel.data(), kernel.size(), initrd.data(), initrd.size());
    }
};

void InteropAndRole() {
    Fixture f;
    const auto normal = f.Create(PairRole::Normal);
    const auto recovery = f.Create(PairRole::Recovery);
    assert(std::equal(normal.begin(), normal.end(), PythonNormalManifest,
                      PythonNormalManifest + sizeof(PythonNormalManifest)));
    VerifiedPair admitted;
    constexpr auto ok = ManifestError::None;
    assert(VerifiedPair::Read(PythonNormalManifest, sizeof(PythonNormalManifest), Slot::A, f.publicKey, admitted) == ok);
    assert(admitted.KernelSize() == f.kernel.size() && admitted.InitrdSize() == f.initrd.size());
    assert(BrookUpdateEqual(admitted.InventoryHash(), f.inventory, 32));
    assert(f.Payloads(admitted) == PayloadError::None);
    uint8_t digest[32];
    BrookUpdateHash(PythonNormalManifest, sizeof(PythonNormalManifest), digest);
    assert(BrookUpdateEqual(admitted.ManifestId(), digest, 32));
    assert(f.Read(normal, Slot::B, admitted) == ok);
    assert(f.Read(normal, Slot::None, admitted) == ManifestError::Role);
    assert(f.Read(normal, Slot::Recovery, admitted) == ManifestError::Role);
    assert(f.Read(recovery, Slot::A, admitted) == ManifestError::Role);
    assert(f.Read(recovery, Slot::Recovery, admitted) == ok);
    assert(f.Payloads(admitted) == PayloadError::None);
}

void ManifestRefusals() {
    Fixture f;
    VerifiedPair admitted;
    auto manifest = f.Create(PairRole::Normal);
    assert(f.Read(manifest, Slot::B, admitted) == ManifestError::None);
    const uint8_t wrongKey[32]{};
    assert(VerifiedPair::Read(manifest.data(), manifest.size(), Slot::A, wrongKey, admitted) == ManifestError::Signature);
    assert(admitted.KernelSize() == 0 && admitted.InitrdSize() == 0);
    assert(f.Payloads(admitted) == PayloadError::NoManifest);
    assert(VerifiedPair::Read(manifest.data(), manifest.size() - 1, Slot::A, f.publicKey, admitted) == ManifestError::Size);
    BrookUpdatePut64(manifest.data() + 16, ~uint64_t{0});
    assert(f.Read(manifest, Slot::A, admitted) == ManifestError::Signature); // untrusted bounds
    f.Sign(manifest);
    assert(f.Read(manifest, Slot::A, admitted) == ManifestError::Bounds);

    manifest = f.Create(PairRole::Normal);
    manifest[12] = 1;
    f.Sign(manifest);
    assert(f.Read(manifest, Slot::A, admitted) == ManifestError::Format);
    manifest = f.Create(PairRole::Normal);
    f.Sign(manifest, false);
    assert(f.Read(manifest, Slot::A, admitted) == ManifestError::Signature);
    manifest = f.Create(PairRole::Normal);
    std::fill_n(manifest.data() + 96, 32, 0);
    f.Sign(manifest);
    assert(f.Read(manifest, Slot::A, admitted) == ManifestError::Inventory);
    manifest = f.Create(PairRole::Recovery);
    manifest[96] = 1;
    f.Sign(manifest);
    assert(f.Read(manifest, Slot::Recovery, admitted) == ManifestError::Inventory);
}

void PairRefusals() {
    Fixture f;
    VerifiedPair admitted;
    assert(f.Read(f.Create(PairRole::Normal), Slot::A, admitted) == ManifestError::None);
    assert(admitted.Verify(f.kernel.data(), f.kernel.size() - 1, f.initrd.data(), f.initrd.size()) == PayloadError::Size);
    f.kernel[127] = 1;
    assert(f.Payloads(admitted) == PayloadError::KernelHash);
    f.kernel[127] = 0;
    f.initrd[509] = 1;
    assert(f.Payloads(admitted) == PayloadError::InitrdHash);
    // Two releases signed with the same key must still have separate pairs.
    Fixture second;
    second.kernel[127] = 2;
    second.initrd[509] = 3;
    assert(second.Read(second.Create(PairRole::Normal), Slot::B, admitted) == ManifestError::None);
    assert(admitted.Verify(second.kernel.data(), second.kernel.size(), f.initrd.data(), f.initrd.size()) == PayloadError::InitrdHash);

    f.kernel[0] = 0;
    assert(f.Read(f.Create(PairRole::Normal), Slot::A, admitted) == ManifestError::None);
    assert(f.Payloads(admitted) == PayloadError::KernelFormat);
    f.kernel[0] = 0x7f;
    f.initrd[511] = 0;
    assert(f.Read(f.Create(PairRole::Normal), Slot::A, admitted) == ManifestError::None);
    assert(f.Payloads(admitted) == PayloadError::InitrdFormat);
    f.initrd[511] = 0xaa;
    std::copy_n(BROOK_BOOT_COMPRESSED_MAGIC, BROOK_BOOT_COMPRESSED_MAGIC_BYTES, f.initrd.begin());
    assert(f.Read(f.Create(PairRole::Normal), Slot::A, admitted) == ManifestError::None);
    assert(f.Payloads(admitted) == PayloadError::InitrdFormat);
}
} // namespace

int main() {
    InteropAndRole();
    ManifestRefusals();
    PairRefusals();
    std::puts("signed boot pair: ok");
}
