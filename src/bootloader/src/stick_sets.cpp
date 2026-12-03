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
#include "../../shared/update/feature_flag_boot.h"
#include "../../shared/update/feature_flag_journal_io.h"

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
// how the loader consumes the legacy boot-set trial marker.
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

static bool DeleteKeepMarker(EFI_HANDLE image, EFI_BOOT_SERVICES* bs) {
    auto* root = OpenRoot(image, bs);
    if (!root) return false;
    EFI_FILE_PROTOCOL* file = nullptr;
    const auto path = reinterpret_cast<CHAR16*>(const_cast<char16_t*>(u"TRIAL.KPT"));
    auto opened = root->Open(root, &file, path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
    bool gone = opened == EFI_NOT_FOUND;
    if (opened == EFI_SUCCESS && file->Delete(file) == EFI_SUCCESS && root->Flush(root) == EFI_SUCCESS) {
        file = nullptr;
        opened = root->Open(root, &file, path, EFI_FILE_MODE_READ, 0);
        gone = opened == EFI_NOT_FOUND;
        if (opened == EFI_SUCCESS) file->Close(file);
    }
    root->Close(root);
    return gone;
}

static bool KeptTrial(EFI_HANDLE image, EFI_BOOT_SERVICES* bs) {
    UINTN keepBytes = 0, setBytes = 0;
    auto* keep = ReadFile(image, bs, u"TRIAL.KPT", &keepBytes, BROOK_STICK_SET_BYTES);
    if (!keep) return false;
    auto* set = ReadFile(image, bs, u"SET.BIN", &setBytes, BROOK_STICK_SET_BYTES);
    const bool match = BrookStickKeepMatches(keep, keepBytes, set, setBytes);
    FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(keep), keepBytes);
    if (set) FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(set), setBytes);
    return DeleteKeepMarker(image, bs) && match;
}

static bool LegacyTrialMatches(EFI_HANDLE image, EFI_BOOT_SERVICES* bs) {
    UINTN markerBytes = 0, setBytes = 0;
    auto* marker = ReadFile(image, bs, u"TRIAL.BIN", &markerBytes, BROOK_STICK_PAYLOAD_ID_BYTES);
    if (!marker) return false;
    auto* set = ReadFile(image, bs, u"SET.BIN", &setBytes, BROOK_STICK_SET_BYTES);
    const bool match = set && setBytes == BROOK_STICK_SET_BYTES &&
        BrookStickTrialMatches(marker, markerBytes, set);
    if (set) FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(set), setBytes);
    FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(marker), markerBytes);
    return match;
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
        const bool fresh = Exists(image, bs, u"TRIAL.BIN");
        const bool run = Exists(image, bs, u"TRIAL.RUN");
        const bool marked = fresh && !run && DeleteKeepMarker(image, bs) &&
            RenameRootFile(image, bs, u"TRIAL.BIN", u"TRIAL.RUN");
        if (marked || (!fresh && run && KeptTrial(image, bs))) {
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
                  uint8_t*& initrd, UINTN& ib, BootStick& out, bool& required) {
    out = {};
    FillStickVolume(image, bs, out);
    uint8_t records[2][BROOK_STICK_SLOTS_BYTES]{};
    bool managed = false;
    const auto* slots = ReadSlots(image, bs, records, managed);
    required = managed;
    if (managed) {
        ConsoleSetQuiet(false);
        if (!LoadManaged(image, bs, slots, kernel, kb, initrd, ib, out)) return false;
        out.set |= BROOK_STICK_MANAGED;
        return true;
    }
    const bool pending = Exists(image, bs, u"TRIAL.BIN");
    const bool run = Exists(image, bs, u"TRIAL.RUN");
    required = pending || run;
    bool tryRoot = !required;
    if (pending && !run) {
        tryRoot = LegacyTrialMatches(image, bs) && DeleteKeepMarker(image, bs) &&
            RenameRootFile(image, bs, u"TRIAL.BIN", u"TRIAL.RUN");
        out.trial = tryRoot ? BROOK_STICK_TRIAL_STARTED : BROOK_STICK_TRIAL_MARK_FAILED;
    } else if (run) {
        tryRoot = !pending && KeptTrial(image, bs);
        out.trial = tryRoot ? BROOK_STICK_TRIAL_STARTED : BROOK_STICK_TRIAL_UNCONFIRMED;
    }
    for (unsigned attempt = 0; attempt < (tryRoot ? 2u : 1u); ++attempt) {
        const bool prev = !tryRoot || attempt != 0;
        if (LoadSet(image, bs, prev ? BROOK_STICK_PREV : BROOK_STICK_ROOT, kernel, kb, initrd, ib, out)) {
            out.set = prev ? BROOK_STICK_PREV : BROOK_STICK_ROOT;
            ConsoleSetQuiet(false);
            if (prev) ConsolePrintLine(out.trial == BROOK_STICK_TRIAL_UNCONFIRMED
                ? u"Brook stick: new set was not confirmed; booting the previous set (PREV)"
                : u"Brook stick: root set invalid; booting the previous set (PREV)");
            else if (out.trial == BROOK_STICK_TRIAL_STARTED)
                ConsolePrintLine(u"Brook stick: trial boot of the new set (one attempt)");
            else ConsolePrintLine(u"Brook stick: root set verified");
            return true;
        }
    }
    ConsoleSetQuiet(false);
    ConsolePrintLine(required ? u"Brook stick: no confirmed fallback for this trial" :
        u"Brook stick: no verified set; using the configured kernel");
    return false;
}

template<unsigned Capacity>
static void ReadFeatureFile(EFI_HANDLE image, EFI_BOOT_SERVICES* bs,
                            const char16_t* name, BootFeatureFile<Capacity>& out) {
    UINTN size = 0;
    const auto* source = ReadFile(image, bs, name, &size, Capacity);
    if (!source) return;
    for (UINTN j = 0; j < size; ++j) out.bytes[j] = source[j];
    out.size = static_cast<uint32_t>(size);
    FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(source), size);
}

namespace {
constexpr const char16_t* JournalNames[] = {u"FEATJ0.BIN", u"FEATJ1.BIN"};

struct FeatureJournalFiles {
    EFI_FILE_PROTOCOL* root;
    EFI_FILE_PROTOCOL* output = nullptr;

    static features::JournalRead Read(void* context, unsigned slot, features::JournalBytes& bytes,
                                      size_t& length) {
        auto& self = *static_cast<FeatureJournalFiles*>(context);
        EFI_FILE_PROTOCOL* file = nullptr;
        const auto opened = self.root->Open(self.root, &file, (CHAR16*)JournalNames[slot], EFI_FILE_MODE_READ, 0);
        if (opened == EFI_NOT_FOUND) return features::JournalRead::Missing;
        if (EFI_ERROR(opened)) return features::JournalRead::Error;
        EFI_GUID infoGuid = EFI_FILE_INFO_ID;
        alignas(EFI_FILE_INFO) uint8_t storage[256];
        UINTN infoSize = sizeof(storage);
        const auto status = file->GetInfo(file, &infoGuid, &infoSize, storage);
        const auto* info = reinterpret_cast<const EFI_FILE_INFO*>(storage);
        if (EFI_ERROR(status) || infoSize < SIZE_OF_EFI_FILE_INFO || (info->Attribute & EFI_FILE_DIRECTORY)) {
            file->Close(file);
            return features::JournalRead::Error;
        }
        length = info->FileSize;
        UINTN count = length;
        const auto read = length <= sizeof(bytes) ? file->Read(file, &count, bytes) : EFI_SUCCESS;
        const auto closed = file->Close(file);
        if (EFI_ERROR(read) || count != length || EFI_ERROR(closed)) return features::JournalRead::Error;
        return features::JournalRead::Present;
    }

    static bool Write(void* context, unsigned slot, const features::JournalBytes& bytes) {
        auto& self = *static_cast<FeatureJournalFiles*>(context);
        UINTN count = 0;
        features::JournalBytes old{};
        // Refuse oversized files and directories rather than changing metadata
        // or truncating unexpected contents. Empty/short torn slots can heal.
        const auto prior = Read(context, slot, old, count);
        if (prior == features::JournalRead::Error || count > sizeof(bytes)) return false;
        constexpr uint64_t mode = EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE;
        auto status = self.root->Open(self.root, &self.output, (CHAR16*)JournalNames[slot],
            mode | (prior == features::JournalRead::Missing ? EFI_FILE_MODE_CREATE : 0), 0);
        if (EFI_ERROR(status)) { self.output = nullptr; return false; }
        count = sizeof(bytes);
        status = self.output->Write(self.output, &count, const_cast<uint8_t*>(bytes));
        return !EFI_ERROR(status) && count == sizeof(bytes);
    }

    static bool Flush(void* context) {
        auto& self = *static_cast<FeatureJournalFiles*>(context);
        const auto status = self.output->Flush(self.output);
        const auto closed = self.output->Close(self.output);
        self.output = nullptr;
        return !EFI_ERROR(status) && !EFI_ERROR(closed);
    }

    ~FeatureJournalFiles() { if (output) output->Close(output); }
};

// The loader may reserve a specific record, but this is not authentication.
// The kernel verifies the ESP-bound record and remote signature before use.
features::GenerationRef FindProposedBytes(const BootFeatureFiles& files,
                                          const features::GenerationRef& proposal) {
    const BootFeatureFile<BootFeatureRecordMax>* lanes[] = {files.local, files.remote};
    for (const auto* lane : lanes) {
        for (unsigned slot = 0; slot < BootFeatureCopies; ++slot) {
            const auto record = features::View(lane[slot]);
            if (!record.size) continue;
            uint8_t digest[32];
            BrookUpdateHash(record.data, record.size, digest);
            if (BrookUpdateEqual(digest, proposal.digest, sizeof(digest))) return proposal;
        }
    }
    return {};
}

void RecordFeatureBoot(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, BootFeatureFiles& files) {
    using namespace features;
    const auto journal = NewestJournal(View(files.journal[0]), View(files.journal[1]));
    if (!journal.revision || journal.revision == ~uint64_t{0}) return;
    // Revisions advance on every write, so none can admit the same attempt twice.
    const auto proposed = journal.trial.phase == TrialPhase::Pending
        ? FindProposedBytes(files, journal.trial.proposal) : GenerationRef{};
    const auto plan = PlanBoot(journal.trial, proposed, journal.revision + 1, BootMode::Normal);
    if (!plan.commit) return;
    auto* root = OpenRoot(image, bs);
    if (!root) return;
    {
        FeatureJournalFiles writer{root};
        const JournalIo io{&writer, FeatureJournalFiles::Read, FeatureJournalFiles::Write,
                           FeatureJournalFiles::Flush};
        if (PersistJournal(io, journal, plan.next) == JournalWrite::Committed) {
            const unsigned active = DecodeJournal(View(files.journal[0])).revision == journal.revision ? 0 : 1;
            auto& copy = files.journal[1 - active];
            if (EncodeJournal({journal.revision + 1, plan.next}, copy.bytes)) {
                copy.size = sizeof(copy.bytes);
                if (plan.provisional) files.flags |= BootFeatureAttemptCommitted;
            }
        }
    }
    root->Close(root);
}
} // namespace

bool ReadStickFeatures(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, const BootStick& stick,
                       bool safe, BootFeatureFiles& out, bool catalogActive) {
    if (stick.volumeValid != 1 || (stick.set != BROOK_STICK_ROOT && !catalogActive)) return false;
    out.safe = safe ? 1u : 0u;
    if (safe) return true;
    const char16_t* local[] = {u"FEATL0.CFG", u"FEATL1.CFG"};
    const char16_t* remote[] = {u"FEATR0.CFG", u"FEATR1.CFG"};
    for (unsigned i = 0; i < BootFeatureCopies; ++i)
        ReadFeatureFile(image, bs, JournalNames[i], out.journal[i]);
    // A supported, empty journal still needs to be handed over so the
    // desktop can create the first local proposal on this root stick.
    if (!out.journal[0].size && !out.journal[1].size) return true;
    for (unsigned i = 0; i < BootFeatureCopies; ++i) {
        ReadFeatureFile(image, bs, local[i], out.local[i]);
        ReadFeatureFile(image, bs, remote[i], out.remote[i]);
    }
    RecordFeatureBoot(image, bs, out);
    return true;
}

}} // namespace brook::bootloader
