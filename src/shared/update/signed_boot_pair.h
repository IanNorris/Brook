#pragma once

#include "boot_compression_magic.h"
#include "executable.h"
#include "install_boot_config.h"
#include "monocypher-ed25519.h"

namespace brook::install_boot {

inline constexpr size_t PairHeaderBytes = 128;
inline constexpr size_t PairSignatureBytes = 64;
inline constexpr size_t PairManifestBytes = PairHeaderBytes + PairSignatureBytes;
inline constexpr size_t PairKernelMax = 16 * 1024u * 1024u;
inline constexpr size_t PairInitrdMax = 64 * 1024u * 1024u;
inline constexpr size_t PairInitrdRawMin = 512;
inline constexpr uint32_t PairInitrdLz4 = 1u << 0;
inline constexpr char PairMagic[] = "BRKPAIR1";
inline constexpr char PairSignDomain[] = "BROOK-SIGNED-BOOT-PAIR-V1";

enum class PairRole : uint32_t { Normal = 1, Recovery = 2 };
enum class ManifestError : uint8_t { None, Size, Signature, Format, Role, Bounds, Inventory };
enum class PayloadError : uint8_t { None, NoManifest, Size, KernelHash, InitrdHash, KernelFormat, InitrdFormat };

// Minimal boot-sector marker. The installer checks FAT consistency.
inline bool PairInitrdRawImage(const uint8_t* image, size_t size) {
    return image && size >= PairInitrdRawMin && !BrookBootCompressed(image, size) &&
           image[510] == 0x55 && image[511] == 0xaa;
}

class VerifiedPair {
public:
    VerifiedPair() = default;

    // The verification key comes from the loader's release trust pin.
    static ManifestError Read(const uint8_t* record, size_t size, Slot slot,
                              const uint8_t (&publicKey)[32], VerifiedPair& out) {
        out = {};
        if (!record || size != PairManifestBytes) return ManifestError::Size;
        uint8_t message[sizeof(PairSignDomain) + PairHeaderBytes]{};
        for (size_t i = 0; i < sizeof(PairSignDomain); ++i)
            message[i] = static_cast<uint8_t>(PairSignDomain[i]);
        for (size_t i = 0; i < PairHeaderBytes; ++i)
            message[sizeof(PairSignDomain) + i] = record[i];
        uint8_t signature[PairSignatureBytes];
        for (size_t i = 0; i < sizeof(signature); ++i)
            signature[i] = record[PairHeaderBytes + i];
        if (crypto_ed25519_check_strict(signature, publicKey, message, sizeof(message)))
            return ManifestError::Signature;
        const uint8_t* header = message + sizeof(PairSignDomain);
        const uint32_t flags = BrookUpdateGet32(header + 12);
        if (!BrookUpdateEqual(header, reinterpret_cast<const uint8_t*>(PairMagic), sizeof(PairMagic) - 1) ||
            (flags & ~PairInitrdLz4)) return ManifestError::Format;
        if (slot != Slot::A && slot != Slot::B && slot != Slot::Recovery) return ManifestError::Role;
        const auto role = static_cast<PairRole>(BrookUpdateGet32(header + 8));
        if (role != (slot == Slot::Recovery ? PairRole::Recovery : PairRole::Normal))
            return ManifestError::Role;

        const uint64_t kernelSize = BrookUpdateGet64(header + 16);
        const uint64_t initrdSize = BrookUpdateGet64(header + 24);
        const size_t minInitrd = flags & PairInitrdLz4 ? BROOK_BOOT_COMPRESSED_PREFIX_BYTES + 1 : PairInitrdRawMin;
        if (kernelSize < 64 || kernelSize > PairKernelMax ||
            initrdSize < minInitrd || initrdSize > PairInitrdMax) return ManifestError::Bounds;
        const uint8_t zeroDigest[32]{};
        const bool hasInventory = !BrookUpdateEqual(header + 96, zeroDigest, sizeof(zeroDigest));
        if (hasInventory != (role == PairRole::Normal)) return ManifestError::Inventory;

        out.m_kernelSize = static_cast<size_t>(kernelSize);
        out.m_initrdSize = static_cast<size_t>(initrdSize);
        out.m_initrdCompressed = flags & PairInitrdLz4;
        for (size_t i = 0; i < sizeof(out.m_kernelHash); ++i) {
            out.m_kernelHash[i] = header[32 + i];
            out.m_initrdHash[i] = header[64 + i];
            out.m_inventoryHash[i] = header[96 + i];
        }
        BrookSha256 hash;
        BrookShaInit(&hash);
        BrookShaAdd(&hash, header, PairHeaderBytes);
        BrookShaAdd(&hash, signature, sizeof(signature));
        BrookShaFinish(&hash, out.m_manifestId);
        return ManifestError::None;
    }

    size_t KernelSize() const { return m_kernelSize; }
    size_t InitrdSize() const { return m_initrdSize; }
    bool InitrdCompressed() const { return m_initrdCompressed; }
    const uint8_t (&KernelHash() const)[32] { return m_kernelHash; }
    const uint8_t (&InitrdHash() const)[32] { return m_initrdHash; }
    const uint8_t (&ManifestId() const)[32] { return m_manifestId; }
    const uint8_t (&InventoryHash() const)[32] { return m_inventoryHash; }

    // Load the exact buffers checked here. Verified read bounds alone do not
    // authorize executing either payload.
    PayloadError Verify(const uint8_t* kernel, size_t kernelSize,
                        const uint8_t* initrd, size_t initrdSize) const {
        if (!m_kernelSize) return PayloadError::NoManifest;
        if (!kernel || kernelSize != m_kernelSize || !initrd || initrdSize != m_initrdSize)
            return PayloadError::Size;
        uint8_t hash[32];
        BrookUpdateHash(kernel, kernelSize, hash);
        if (!BrookUpdateEqual(hash, m_kernelHash, sizeof(hash))) return PayloadError::KernelHash;
        BrookUpdateHash(initrd, initrdSize, hash);
        if (!BrookUpdateEqual(hash, m_initrdHash, sizeof(hash))) return PayloadError::InitrdHash;
        if (!BrookUpdateExecutable(kernel, kernelSize)) return PayloadError::KernelFormat;
        if (m_initrdCompressed ? !BrookBootCompressed(initrd, initrdSize) :
                                 !PairInitrdRawImage(initrd, initrdSize))
            return PayloadError::InitrdFormat;
        return PayloadError::None;
    }

private:
    size_t m_kernelSize = 0, m_initrdSize = 0;
    bool m_initrdCompressed = false;
    uint8_t m_kernelHash[32]{}, m_initrdHash[32]{}, m_inventoryHash[32]{}, m_manifestId[32]{};
};

} // namespace brook::install_boot
