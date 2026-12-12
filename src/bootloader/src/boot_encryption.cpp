#include "boot_encryption.h"
#include "boot_catalog_load.h"
#include "boot_public_key.h"
#include "fs.h"
#include "memory.h"
#include "update/boot_catalog.h"
#include "update/stick_slots.h"

namespace brook::bootloader {

boot_encryption::Authorization ReadRtxEncryptionAuthorization(
    EFI_HANDLE image, EFI_BOOT_SERVICES* bs, const BootStick& selected,
    const BootCatalogHandoff& catalog)
{
    const char16_t* path = nullptr;
    char16_t catalogPath[BROOK_BOOT_CATALOG_PATH_BYTES]{};
    if (catalog.id) {
        char relative[BROOK_BOOT_CATALOG_PATH_BYTES]{};
        if (catalog.platform != BootCatalogRtx || !BrookBootCatalogPath(relative, catalog.id, "ENCBOOT.BIN"))
            return {};
        for (unsigned i = 0; relative[i]; ++i)
            catalogPath[i] = relative[i] == '/' ? u'\\' : char16_t(relative[i]);
        path = catalogPath;
    } else {
        switch (selected.set & ~BROOK_STICK_MANAGED) {
        case BROOK_STICK_ROOT: path = u"ENCBOOT.BIN"; break;
        case BROOK_STICK_PREV: path = u"PREV\\ENCBOOT.BIN"; break;
        case BROOK_STICK_PREV2: path = u"PREV2\\ENCBOOT.BIN"; break;
        default: return {};
        }
    }

    UINTN bytes = 0;
    const uint8_t* proof = ReadFile(image, bs, path, &bytes, boot_encryption::HandoffProofBytes);
    constexpr BootPublicKey key(BROOK_BOOT_ENCRYPTION_KEY);
    if (!proof) {
#if defined(BROOK_BOOT_ENCRYPTION_PROOF)
        // Compiled proof: root set only, and only when no file exists. It
        // still has to match this exact kernel/INITRD pair, key and floor.
        if (catalog.id || (selected.set & ~BROOK_STICK_MANAGED) != BROOK_STICK_ROOT) return {};
        static constexpr char hex[] = BROOK_BOOT_ENCRYPTION_PROOF;
        static_assert(sizeof hex == 2 * boot_encryption::HandoffProofBytes + 1, "compiled proof size");
        uint8_t compiled[boot_encryption::HandoffProofBytes];
        auto nibble = [](char ch) { return uint8_t(ch <= '9' ? ch - '0' : ch - 'a' + 10); };
        for (unsigned i = 0; i < sizeof compiled; ++i)
            compiled[i] = uint8_t(nibble(hex[2 * i]) * 16 + nibble(hex[2 * i + 1]));
        return boot_encryption::Verify(compiled, sizeof compiled, key.bytes, BROOK_BOOT_ENCRYPTION_MIN_VERSION,
                                       selected.kernelSha256, selected.initrdSha256);
#else
        return {};
#endif
    }
    const auto result = boot_encryption::Verify(proof, bytes, key.bytes, BROOK_BOOT_ENCRYPTION_MIN_VERSION,
                                                selected.kernelSha256, selected.initrdSha256);
    FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(proof), bytes);
    return result;
}

} // namespace brook::bootloader
