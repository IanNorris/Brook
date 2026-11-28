// Boot-stick file sets (STICK_SETS=1): root set, PREV/ set and a one-shot
// trial marker. See src/shared/update/stick_slots.h for the record format.
#include "stick_sets.h"
#include "fs.h"
#include "memory.h"
#include "boot_payload.h"
#include "console.h"
#include "recovery_device_path.h"
#include "../../shared/update/stick_slots.h"
#include "../../shared/update/executable.h"

#include "Protocol/LoadedImage.h"
#include "Protocol/SimpleFileSystem.h"
#include "Protocol/DevicePath.h"
#include "Guid/FileInfo.h"

namespace brook { namespace bootloader {

static uint8_t g_pathCopy[4096];

static uint32_t DevicePathBytes(const EFI_DEVICE_PATH_PROTOCOL* raw) {
    if (!raw) return 0;
    const auto* p = reinterpret_cast<const uint8_t*>(raw);
    uint32_t at = 0;
    for (unsigned nodes = 0; nodes < 128 && at <= 4092; ++nodes) {
        const uint32_t len = uint32_t(p[at + 2]) | (uint32_t(p[at + 3]) << 8);
        if (len < 4 || len > 4096 - at) return 0;
        if (p[at] == 0x7f) return p[at + 1] == 0xff && len == 4 ? at + 4 : 0;
        at += len;
    }
    return 0;
}

void FillStickVolume(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, BootStick& out) {
    EFI_GUID loadedGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID, pathGuid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL* loaded = nullptr;
    if (EFI_ERROR(bs->HandleProtocol(image, &loadedGuid, reinterpret_cast<void**>(&loaded))) ||
        !loaded || !loaded->DeviceHandle) return;
    EFI_DEVICE_PATH_PROTOCOL* raw = nullptr;
    if (EFI_ERROR(bs->HandleProtocol(loaded->DeviceHandle, &pathGuid, reinterpret_cast<void**>(&raw)))) return;
    const uint32_t bytes = DevicePathBytes(raw);
    if (!bytes || bytes > sizeof(g_pathCopy)) return;
    for (uint32_t i = 0; i < bytes; ++i) g_pathCopy[i] = reinterpret_cast<const uint8_t*>(raw)[i];
    RecoveryEspPath parsed{};
    if (!RecoveryParseEspPath(g_pathCopy, bytes, parsed)) return;
    out.volumeValid = 1;
    out.partitionNumber = parsed.partitionNumber;
    out.firstLba = parsed.first;
    out.sectors = parsed.sectors;
    for (unsigned i = 0; i < 16; ++i) out.partitionGuid[i] = parsed.guid[i];
}

static EFI_FILE_PROTOCOL* OpenRoot(EFI_HANDLE image, EFI_BOOT_SERVICES* bs) {
    EFI_GUID loadedGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID, fsGuid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL* loaded = nullptr;
    if (EFI_ERROR(bs->HandleProtocol(image, &loadedGuid, reinterpret_cast<void**>(&loaded))) || !loaded) return nullptr;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* fs = nullptr;
    if (EFI_ERROR(bs->OpenProtocol(loaded->DeviceHandle, &fsGuid, reinterpret_cast<void**>(&fs), image, nullptr,
                                   EFI_OPEN_PROTOCOL_GET_PROTOCOL)) || !fs) return nullptr;
    EFI_FILE_PROTOCOL* root = nullptr;
    if (EFI_ERROR(fs->OpenVolume(fs, &root))) return nullptr;
    return root;
}

static bool Exists(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, const char16_t* path) {
    EFI_FILE_PROTOCOL* root = OpenRoot(image, bs);
    if (!root) return false;
    EFI_FILE_PROTOCOL* file = nullptr;
    const bool found = !EFI_ERROR(root->Open(root, &file, (CHAR16*)path, EFI_FILE_MODE_READ, 0));
    if (found) file->Close(file);
    root->Close(root);
    return found;
}

// Rename root file `from` to `to` (same directory) through SetInfo. This is
// the only write the loader makes, and only when a trial marker exists.
static bool RenameRootFile(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, const char16_t* from, const char16_t* to) {
    EFI_FILE_PROTOCOL* root = OpenRoot(image, bs);
    if (!root) return false;
    EFI_FILE_PROTOCOL* file = nullptr;
    if (EFI_ERROR(root->Open(root, &file, (CHAR16*)from, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
        root->Close(root);
        return false;
    }
    EFI_GUID infoGuid = EFI_FILE_INFO_ID;
    alignas(8) UINT8 buffer[512];
    UINTN size = sizeof(buffer) - 64;
    bool ok = !EFI_ERROR(file->GetInfo(file, &infoGuid, &size, buffer)) && size >= SIZE_OF_EFI_FILE_INFO;
    if (ok) {
        auto* info = reinterpret_cast<EFI_FILE_INFO*>(buffer);
        UINTN n = 0;
        while (to[n] && n < 31) { info->FileName[n] = to[n]; ++n; }
        info->FileName[n] = 0;
        info->Size = SIZE_OF_EFI_FILE_INFO + (n + 1) * sizeof(CHAR16);
        ok = !EFI_ERROR(file->SetInfo(file, &infoGuid, info->Size, info)) && !EFI_ERROR(file->Flush(file));
    }
    file->Close(file);
    root->Close(root);
    return ok;
}

static bool LoadSet(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, unsigned slot, uint8_t*& kernel, UINTN& kb,
                    uint8_t*& initrd, UINTN& ib, BootStick& out, const uint8_t* expected = nullptr) {
    kernel = initrd = nullptr; kb = ib = 0;
    static const char16_t* const records[] = {u"SET.BIN", u"PREV\\SET.BIN", u"PREV2\\SET.BIN"};
    static const char16_t* const kernels[] = {u"KERNEL\\BROOK.ELF", u"PREV\\BROOK.ELF", u"PREV2\\BROOK.ELF"};
    static const char16_t* const initrds[] = {u"INITRD.IMG", u"PREV\\INITRD.IMG", u"PREV2\\INITRD.IMG"};
    const auto index = slot - 1;
    UINTN rn = 0;
    uint8_t* record = ReadFile(image, bs, records[index], &rn, BROOK_STICK_SET_BYTES);
    if (!record) return false;
    bool ok = rn == BROOK_STICK_SET_BYTES && BrookStickSetValid(record) &&
        (!expected || BrookStickSlotBound(expected, record));
    if (ok) {
        kernel = ReadFile(image, bs, kernels[index], &kb, BROOK_STICK_SET_KERNEL_MAX);
        initrd = kernel ? ReadFile(image, bs, initrds[index], &ib,
                                   BROOK_STICK_SET_INITRD_MAX) : nullptr;
        ok = kernel && initrd && BrookStickSetMatches(record, kernel, kb, initrd, ib) &&
             ExpandBootPayload(bs, kernel, kb, BootPayloadKind::Kernel, BROOK_STICK_SET_KERNEL_MAX) &&
             BrookUpdateExecutable(kernel, kb) &&
             ExpandBootPayload(bs, initrd, ib, BootPayloadKind::Initrd, BROOK_STICK_SET_INITRD_MAX);
        if (ok) {
            for (unsigned i = 0; i < 32; ++i) {
                out.kernelSha256[i] = BrookStickSetKernelSha(record)[i];
                out.initrdSha256[i] = BrookStickSetInitrdSha(record)[i];
            }
        }
    }
    FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(record), rn);
    if (!ok) {
        if (initrd) FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(initrd), ib);
        if (kernel) FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(kernel), kb);
        kernel = initrd = nullptr; kb = ib = 0;
    }
    return ok;
}

static const uint8_t* ReadSlots(EFI_HANDLE image, EFI_BOOT_SERVICES* bs,
                                uint8_t (&records)[2][BROOK_STICK_SLOTS_BYTES], bool& managed) {
    managed = false;
    for (unsigned i = 0; i < 2; ++i) {
        UINTN bytes = 0;
        FileReadState state{};
        auto* data = ReadFile(image, bs, i ? u"SLOT1.BIN" : u"SLOT0.BIN", &bytes,
                              BROOK_STICK_SLOTS_BYTES, 0, &state);
        managed |= state != FileReadState::Missing;
        if (data) {
            if (bytes == BROOK_STICK_SLOTS_BYTES)
                for (unsigned j = 0; j < bytes; ++j) records[i][j] = data[j];
            FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(data), bytes);
        }
    }
    const int index = BrookStickSlotsNewest(records[0], records[1]);
    return index < 0 ? nullptr : records[index];
}

static bool LoadManaged(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, const uint8_t* slots,
                        uint8_t*& kernel, UINTN& kb, uint8_t*& initrd, UINTN& ib, BootStick& out) {
    // The authenticated update receiver checks this capability in incoming EFI.
    ConsolePrintLine(u"BROOK-STICK-SLOTS-1");
    if (!slots) return false;
    const auto* pending = slots + 120;
    if (BrookStickDigestPresent(pending)) {
        if (Exists(image, bs, u"TRIAL.BIN") && !Exists(image, bs, u"TRIAL.RUN") &&
            RenameRootFile(image, bs, u"TRIAL.BIN", u"TRIAL.RUN")) {
            out.trial = BROOK_STICK_TRIAL_STARTED;
            if (LoadSet(image, bs, BROOK_STICK_ROOT, kernel, kb, initrd, ib, out, pending)) {
                out.set = BROOK_STICK_ROOT;
                ConsolePrintLine(u"Brook stick: trial boot of the new set (one attempt)");
                return true;
            }
        }
        out.trial = BROOK_STICK_TRIAL_UNCONFIRMED;
    }
    for (unsigned i = 0; i < BROOK_STICK_SLOTS_COUNT && slots[16 + i]; ++i) {
        const unsigned slot = slots[16 + i];
        if (!LoadSet(image, bs, slot, kernel, kb, initrd, ib, out, BrookStickSlotExpected(slots, slot))) continue;
        out.set = slot;
        ConsolePrintLine(slot == BROOK_STICK_ROOT ? u"Brook stick: root set verified" :
            slot == BROOK_STICK_PREV ? u"Brook stick: confirmed set PREV verified" :
                                     u"Brook stick: confirmed set PREV2 verified");
        return true;
    }
    return false;
}

bool LoadStickSet(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, uint8_t*& kernel, UINTN& kb,
                  uint8_t*& initrd, UINTN& ib, BootStick& out, bool& managed) {
    out = {};
    FillStickVolume(image, bs, out);
    uint8_t records[2][BROOK_STICK_SLOTS_BYTES]{};
    const auto* slots = ReadSlots(image, bs, records, managed);
    if (managed) {
        ConsoleSetQuiet(false);
        if (!LoadManaged(image, bs, slots, kernel, kb, initrd, ib, out)) return false;
        out.set |= BROOK_STICK_MANAGED;
        return true;
    }
    const bool pending = Exists(image, bs, u"TRIAL.BIN");
    const bool run = Exists(image, bs, u"TRIAL.RUN");
    const int first = BrookStickFirstSet(pending, run);
    if (pending) {
        // One attempt for the new set: consume the marker before booting it.
        if (RenameRootFile(image, bs, u"TRIAL.BIN", u"TRIAL.RUN")) out.trial = BROOK_STICK_TRIAL_STARTED;
        else out.trial = BROOK_STICK_TRIAL_MARK_FAILED;
    } else if (run) {
        out.trial = BROOK_STICK_TRIAL_UNCONFIRMED;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool prev = (attempt == 0) == (first == BROOK_STICK_PREV);
        if (LoadSet(image, bs, prev ? BROOK_STICK_PREV : BROOK_STICK_ROOT, kernel, kb, initrd, ib, out)) {
            out.set = prev ? BROOK_STICK_PREV : BROOK_STICK_ROOT;
            ConsoleSetQuiet(false);
            if (prev) ConsolePrintLine(out.trial == BROOK_STICK_TRIAL_UNCONFIRMED
                ? u"Brook stick: new set was not confirmed; booting the previous set (PREV)"
                : u"Brook stick: root set invalid; booting the previous set (PREV)");
            else if (out.trial == BROOK_STICK_TRIAL_STARTED)
                ConsolePrintLine(u"Brook stick: trial boot of the new set (one attempt)");
            else if (out.trial == BROOK_STICK_TRIAL_MARK_FAILED)
                ConsolePrintLine(u"Brook stick: could not mark the trial; booting the new set");
            else ConsolePrintLine(u"Brook stick: root set verified");
            return true;
        }
    }
    ConsoleSetQuiet(false);
    ConsolePrintLine(u"Brook stick: no verified set; using the configured kernel");
    return false;
}

}} // namespace brook::bootloader
