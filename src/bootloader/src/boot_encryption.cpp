#include "boot_encryption.h"
#include "boot_catalog_load.h"
#include "boot_public_key.h"
#include "fs.h"
#include "memory.h"
#include "update/boot_catalog.h"
#include "update/boot_encryption_cfg.h"
#include "update/stick_slots.h"

namespace brook::bootloader {

boot_encryption::Authorization ReadRtxEncryptionAuthorization(
    EFI_HANDLE image, EFI_BOOT_SERVICES* bs, const BootStick& selected,
    const BootCatalogHandoff& catalog)
{
    const char16_t* path = nullptr;
    const char16_t* cfgPath = nullptr;   // the set's BROOK.CFG (ENCBOOT= line, option B)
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
        case BROOK_STICK_ROOT: path = u"ENCBOOT.BIN"; cfgPath = u"BROOK.CFG"; break;
        case BROOK_STICK_PREV: path = u"PREV\\ENCBOOT.BIN"; cfgPath = u"PREV\\BROOK.CFG"; break;
        case BROOK_STICK_PREV2: path = u"PREV2\\ENCBOOT.BIN"; cfgPath = u"PREV2\\BROOK.CFG"; break;
        default: return {};
        }
    }

    constexpr BootPublicKey key(BROOK_BOOT_ENCRYPTION_KEY);
    const auto verify = [&](const uint8_t* proof, UINTN bytes) {
        return boot_encryption::Verify(proof, bytes, key.bytes, BROOK_BOOT_ENCRYPTION_MIN_VERSION,
                                       selected.kernelSha256, selected.initrdSha256);
    };
    // 1. An ENCBOOT.BIN sidecar for the selected set.
    UINTN bytes = 0;
    if (const uint8_t* proof = ReadFile(image, bs, path, &bytes, boot_encryption::HandoffProofBytes)) {
        const auto result = verify(proof, bytes);
        FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(proof), bytes);
        return result;
    }
    // 2. The proof line in the selected set's BROOK.CFG: it is installed and
    // archived with its pair, so the loader binary stays the same across sets.
    if (cfgPath) {
        UINTN cfgBytes = 0;
        if (const uint8_t* cfg = ReadFile(image, bs, cfgPath, &cfgBytes, 16384)) {
            uint8_t proof[boot_encryption::CfgProofBytes];
            const bool found = boot_encryption::FindCfgProof(cfg, cfgBytes, proof);
            FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(cfg), cfgBytes ? cfgBytes : 1);
            if (found) return verify(proof, sizeof proof);
        }
    }
#if defined(BROOK_BOOT_ENCRYPTION_PROOF)
    // 3. Compiled proof (transition builds only): root set, no file or line.
    // It still has to match this exact kernel/INITRD pair, key and floor.
    if (catalog.id || (selected.set & ~BROOK_STICK_MANAGED) != BROOK_STICK_ROOT) return {};
    static constexpr char hex[] = BROOK_BOOT_ENCRYPTION_PROOF;
    static_assert(sizeof hex == 2 * boot_encryption::HandoffProofBytes + 1, "compiled proof size");
    uint8_t compiled[boot_encryption::HandoffProofBytes];
    auto nibble = [](char ch) { return uint8_t(ch <= '9' ? ch - '0' : ch - 'a' + 10); };
    for (unsigned i = 0; i < sizeof compiled; ++i)
        compiled[i] = uint8_t(nibble(hex[2 * i]) * 16 + nibble(hex[2 * i + 1]));
    return verify(compiled, sizeof compiled);
#else
    return {};
#endif
}

} // namespace brook::bootloader
