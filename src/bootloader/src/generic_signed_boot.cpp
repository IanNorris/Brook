#include "generic_signed_boot.h"
#include "console.h"
#include "fs.h"
#include "memory.h"
#include "update/signed_boot_pair.h"

namespace brook::bootloader {
namespace {
using namespace install_boot;

struct FileBuffer {
    EFI_BOOT_SERVICES* services;
    uint8_t* data = nullptr;
    UINTN size = 0;

    ~FileBuffer() {
        if (data) FreePages(services, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(data), size);
    }
    void Read(EFI_HANDLE image, const char16_t* path, UINTN limit, FileReadState* state = nullptr) {
        data = ReadFile(image, services, path, &size, limit, 0, state);
    }
    uint8_t* Release() {
        auto* owned = data;
        data = nullptr;
        return owned;
    }
};

struct SlotFiles {
    const char16_t* name;
    const char16_t* manifest;
    const char16_t* kernel;
    const char16_t* initrd;
};

constexpr SlotFiles Files(Slot slot) {
    switch (slot) {
    case Slot::A: return {u"A", u"BROOK\\SLOTS\\A\\PAIR.SIG",
                          u"BROOK\\SLOTS\\A\\KERNEL.ELF", u"BROOK\\SLOTS\\A\\INITRD.IMG"};
    case Slot::B: return {u"B", u"BROOK\\SLOTS\\B\\PAIR.SIG",
                          u"BROOK\\SLOTS\\B\\KERNEL.ELF", u"BROOK\\SLOTS\\B\\INITRD.IMG"};
    case Slot::Recovery: return {u"Recovery", u"BROOK\\RECOVERY\\PAIR.SIG",
                                 u"BROOK\\RECOVERY\\KERNEL.ELF", u"BROOK\\RECOVERY\\INITRD.IMG"};
    default: return {};
    }
}

struct ReleasePin {
    uint8_t key[32]{};

    constexpr explicit ReleasePin(const char (&hex)[65]) {
        for (size_t i = 0; i < sizeof(key); ++i)
            key[i] = static_cast<uint8_t>((detail::Hex(hex[2 * i]) << 4) + detail::Hex(hex[2 * i + 1]));
    }
};
constexpr ReleasePin PublicKey(BROOK_GENERIC_BOOT_PUBLIC_KEY);

const char16_t* ConfigError(Error error) {
    switch (error) {
    case Error::TooLarge:
    case Error::LineTooLong: return u"size limit exceeded";
    case Error::InvalidCharacter: return u"invalid character";
    case Error::ExpectedAssignment: return u"expected key=value";
    case Error::UnknownField: return u"unknown field";
    case Error::InvalidValue: return u"invalid value";
    case Error::DuplicateField: return u"duplicate field";
    case Error::MissingField: return u"missing required field";
    case Error::ConflictingFields: return u"conflicting slot choices";
    default: return u"invalid config";
    }
}

Slots ReadSlots(EFI_HANDLE image, EFI_BOOT_SERVICES* services) {
    FileBuffer file{services};
    FileReadState state{};
    file.Read(image, u"BROOK\\SLOTS.CFG", MaxConfigBytes, &state);
    Slots config{};
    if (state == FileReadState::Missing) {
        ConsolePrintLine(u"BROOK\\SLOTS.CFG missing; selecting signed recovery.");
        return config;
    }
    if (state == FileReadState::Failed) {
        ConsolePrintLine(u"BROOK\\SLOTS.CFG could not be read within its size limit; selecting signed recovery.");
        return config;
    }
    const auto parsed = ParseSlots(file.data ? reinterpret_cast<const char*>(file.data) : "", file.size, config);
    if (parsed.status != Status::Valid) {
        ConsolePrint(u"BROOK\\SLOTS.CFG");
        if (parsed.line) {
            ConsolePrint(u":");
            ConsolePrintDec(parsed.line);
        }
        ConsolePrint(u": ");
        ConsolePrint(ConfigError(parsed.error));
        ConsolePrintLine(u"; selecting signed recovery.");
    }
    return config;
}

const char16_t* RejectedManifest(ManifestError error) {
    switch (error) {
    case ManifestError::Signature: return u"invalid signature";
    case ManifestError::Format: return u"invalid manifest format";
    case ManifestError::Role: return u"manifest role does not match this slot";
    case ManifestError::Bounds: return u"payload length out of bounds";
    case ManifestError::Inventory: return u"invalid install inventory digest";
    default: return u"manifest missing, unreadable, or wrong size";
    }
}

bool LoadPair(EFI_HANDLE image, EFI_BOOT_SERVICES* services, Slot slot,
              uint8_t*& kernel, UINTN& kernelSize, uint8_t*& initrd, UINTN& initrdSize) {
    const auto files = Files(slot);
    if (!files.name) return false;
    ConsolePrint(u"Brook signed slot ");
    ConsolePrint(files.name);
    ConsolePrint(u": ");
    FileBuffer record{services};
    record.Read(image, files.manifest, PairManifestBytes);
    VerifiedPair pair;
    const auto error = VerifiedPair::Read(record.data, record.size, slot, PublicKey.key, pair);
    if (error != ManifestError::None) {
        ConsolePrintLine(RejectedManifest(error));
        return false;
    }

    // Full reads with the authenticated sizes as allocation caps. A file
    // smaller than the signed size fails Verify, as does changed content.
    FileBuffer code{services}, root{services};
    code.Read(image, files.kernel, pair.KernelSize());
    root.Read(image, files.initrd, pair.InitrdSize());
    if (pair.Verify(code.data, code.size, root.data, root.size) != PayloadError::None) {
        ConsolePrintLine(u"verified manifest does not admit the kernel/initrd files");
        return false;
    }
    kernelSize = code.size;
    initrdSize = root.size;
    kernel = code.Release();
    initrd = root.Release();
    ConsolePrintLine(u"verified");
    return true;
}
} // namespace

bool LoadGenericSignedBoot(EFI_HANDLE image, EFI_BOOT_SERVICES* services, bool requestRecovery,
                           uint8_t*& kernel, UINTN& kernelSize, uint8_t*& initrd,
                           UINTN& initrdSize, bool& recovery) {
    const Slots config = requestRecovery ? Slots{} : ReadSlots(image, services);
    if (config.trial != Slot::None)
        ConsolePrintLine(u"Trial skipped until boot attempts can be recorded.");
    const auto order = ChooseBootOrder(config, false);
    for (size_t i = 0; i < order.count; ++i) {
        const auto slot = order.attempts[i];
        if (LoadPair(image, services, slot, kernel, kernelSize, initrd, initrdSize)) {
            recovery = slot == Slot::Recovery;
            return true;
        }
    }
    return false;
}

} // namespace brook::bootloader
