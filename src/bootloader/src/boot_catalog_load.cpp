#include "boot_catalog_load.h"
#include "console.h"
#include "fs.h"
#include "memory.h"
#include "../../shared/update/boot_catalog_approval.h"
#include "../../shared/update/executable.h"
#include "../../shared/update/boot_compression_magic.h"
#include "Guid/FileInfo.h"
#include "Protocol/LoadedImage.h"
#include "Protocol/SimpleFileSystem.h"

namespace brook { namespace bootloader {
namespace {
constexpr UINTN MaxSafeFile = ~UINTN{0} - EFI_PAGE_SIZE;

void ToFirmwarePath(const char* path, char16_t (&out)[80])
{
    unsigned i = 0;
    for (; path[i] && i + 1 < 80; ++i) out[i] = path[i] == '/' ? u'\\' : char16_t(path[i]);
    out[i] = 0;
}

struct FirmwareFile {
    EFI_BOOT_SERVICES* bs;
    uint8_t* data = nullptr;
    UINTN bytes = 0;
    ~FirmwareFile() {
        if (data) FreePages(bs, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(data), bytes);
    }
    uint8_t* release() {
        auto* result = data;
        data = nullptr;
        return result;
    }
};

EFI_FILE_PROTOCOL* OpenCatalogRoot(EFI_HANDLE image, EFI_BOOT_SERVICES* bs)
{
    EFI_GUID loadedGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    EFI_GUID fsGuid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL* loaded = nullptr;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* fs = nullptr;
    EFI_FILE_PROTOCOL* root = nullptr;
    if (EFI_ERROR(bs->HandleProtocol(image, &loadedGuid, reinterpret_cast<void**>(&loaded))) ||
        !loaded || EFI_ERROR(bs->OpenProtocol(loaded->DeviceHandle, &fsGuid,
            reinterpret_cast<void**>(&fs), image, nullptr, EFI_OPEN_PROTOCOL_GET_PROTOCOL)) ||
        !fs || EFI_ERROR(fs->OpenVolume(fs, &root))) return nullptr;
    return root;
}

bool MatchTicket(EFI_FILE_PROTOCOL* file, uint64_t id, uint64_t token)
{
    uint8_t ticket[BROOK_BOOT_CATALOG_TICKET_BYTES + 1]{};
    UINTN count = sizeof(ticket);
    return !EFI_ERROR(file->Read(file, &count, ticket)) &&
        BrookBootCatalogTicketMatches(ticket, count, id, token);
}

bool ConsumeKeep(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, uint64_t id, uint64_t token)
{
    char ascii[BROOK_BOOT_CATALOG_PATH_BYTES];
    char16_t consumed[BROOK_BOOT_CATALOG_PATH_BYTES];
    if (!BrookBootCatalogTicket(ascii, id, token, 1)) return false;
    ToFirmwarePath(ascii, consumed);

    auto* root = OpenCatalogRoot(image, bs);
    if (!root) return false;
    EFI_FILE_PROTOCOL* marker = nullptr;
    bool allowed = root->Open(root, &marker, reinterpret_cast<CHAR16*>(consumed),
                              EFI_FILE_MODE_READ, 0) == EFI_SUCCESS;
    if (allowed) {
        allowed = MatchTicket(marker, id, token);
        marker->Close(marker);
    }

    char16_t keep[] = u"BOOTKEEP.BIN";
    const auto path = reinterpret_cast<CHAR16*>(keep);
    marker = nullptr;
    if (allowed && root->Open(root, &marker, path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)
                       == EFI_SUCCESS) {
        if (MatchTicket(marker, id, token)) {
            allowed = marker->Delete(marker) == EFI_SUCCESS && root->Flush(root) == EFI_SUCCESS;
            marker = nullptr;
            if (allowed) {
                const auto result = root->Open(root, &marker, path, EFI_FILE_MODE_READ, 0);
                allowed = result == EFI_NOT_FOUND;
                if (result == EFI_SUCCESS) marker->Close(marker);
            }
        } else {
            marker->Close(marker);
            allowed = false;
        }
    } else allowed = false;
    root->Close(root);
    return allowed;
}

bool ConsumeTicket(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, uint64_t id, uint64_t token)
{
    if (!token) return false;
    char ascii[80];
    char16_t pending[80], consumed[80];
    BrookBootCatalogTicket(ascii, id, token, 0);
    ToFirmwarePath(ascii, pending);
    BrookBootCatalogTicket(ascii, id, token, 1);
    ToFirmwarePath(ascii, consumed);
    auto* root = OpenCatalogRoot(image, bs);
    if (!root) return false;
    EFI_FILE_PROTOCOL *file = nullptr, *already = nullptr;
    bool ok = root->Open(root, &already, reinterpret_cast<CHAR16*>(consumed), EFI_FILE_MODE_READ, 0) == EFI_NOT_FOUND;
    if (already) already->Close(already);
    if (ok) ok = !EFI_ERROR(root->Open(root, &file, reinterpret_cast<CHAR16*>(pending),
                                      EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0));
    if (ok) ok = MatchTicket(file, id, token);
    if (ok) {
        EFI_GUID infoGuid = EFI_FILE_INFO_ID;
        alignas(8) uint8_t storage[512];
        UINTN count = sizeof(storage);
        ok = !EFI_ERROR(file->GetInfo(file, &infoGuid, &count, storage)) &&
             count >= SIZE_OF_EFI_FILE_INFO;
        if (ok) {
            auto* info = reinterpret_cast<EFI_FILE_INFO*>(storage);
            // Use an absolute destination so nested filename resolution is
            // independent of the firmware driver's current-directory rules.
            info->FileName[0] = u'\\';
            unsigned i = 0;
            for (; consumed[i]; ++i) info->FileName[1 + i] = consumed[i];
            info->FileName[1 + i] = 0;
            info->Size = SIZE_OF_EFI_FILE_INFO + (i + 2) * sizeof(CHAR16);
            ok = !EFI_ERROR(file->SetInfo(file, &infoGuid, info->Size, info)) &&
                 !EFI_ERROR(file->Flush(file));
        }
    }
    if (file) file->Close(file);
    root->Close(root);
    return ok;
}

bool LoadPair(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, unsigned platform,
              const BrookBootCatalogEntry& entry, uint64_t token,
              uint8_t*& kernel, UINTN& kb, uint8_t*& initrd, UINTN& ib, BootCatalogHandoff& selected)
{
    char ascii[80];
    char16_t path[80];
    FirmwareFile k{bs}, i{bs};
    BrookBootCatalogPath(ascii, entry.id, "KERNEL.ELF");
    ToFirmwarePath(ascii, path);
    k.data = ReadFile(image, bs, path, &k.bytes, static_cast<UINTN>(entry.kernelBytes));
    if (!k.data || k.bytes != entry.kernelBytes || !BrookUpdateExecutable(k.data, k.bytes)) return false;
    BrookBootCatalogPath(ascii, entry.id, "INITRD.IMG");
    ToFirmwarePath(ascii, path);
    i.data = ReadFile(image, bs, path, &i.bytes, static_cast<UINTN>(entry.initrdBytes));
    if (!i.data || i.bytes != entry.initrdBytes || BrookBootCompressed(i.data, i.bytes)) return false;
    uint8_t digest[32];
    BrookUpdateHash(k.data, k.bytes, digest);
    if (!BrookUpdateEqual(digest, entry.kernelSha, sizeof(digest))) return false;
    BrookUpdateHash(i.data, i.bytes, digest);
    if (!BrookUpdateEqual(digest, entry.initrdSha, sizeof(digest))) return false;
    kb = k.bytes; ib = i.bytes;
    kernel = k.release(); initrd = i.release();
    selected.id = entry.id;
    selected.trial = token;
    selected.kernelBytes = kb;
    selected.initrdBytes = ib;
    selected.platform = platform;
    for (unsigned n = 0; n < 32; ++n) {
        selected.kernelSha256[n] = entry.kernelSha[n];
        selected.initrdSha256[n] = entry.initrdSha[n];
    }
    ConsoleSetQuiet(false);
    ConsolePrint(u"Brook catalog boot slot ");
    ConsolePrintHex(entry.id);
    ConsolePrintLine(token ? u" trial" : u" verified");
    return true;
}
} // namespace

BootCatalogResult LoadBootCatalog(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, unsigned platform,
    uint8_t*& kernel, UINTN& kb, uint8_t*& initrd, UINTN& ib, BootCatalogHandoff& selected, bool* selectedActive)
{
    if (selectedActive) *selectedActive = false;
    // First migration publishes both tables before enabling the catalog.
    // Failure during provisioning leaves the legacy boot path available.
    FileReadState enabled{};
    UINTN markerBytes = 0;
    ReadFile(image, bs, u"BOOTCAT.OK", &markerBytes, 0, 0, &enabled);
    if (enabled == FileReadState::Missing) return BootCatalogResult::Absent;
    if (enabled != FileReadState::Empty) return BootCatalogResult::Blocked;
    FirmwareFile tables[2]{{bs}, {bs}};
    BrookBootCatalogView views[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        auto& table = tables[i];
        table.data = ReadFile(image, bs, i ? u"BOOT1.TBL" : u"BOOT0.TBL", &table.bytes, MaxSafeFile);
        if (table.data) BrookBootCatalogParse(table.data, table.bytes, platform, &views[i]);
    }
    const int chosen = BrookBootCatalogChoose(&views[0], &views[1]);
    if (chosen < 0) return BootCatalogResult::Blocked;
    const auto& view = views[chosen];
    ConsolePrintLine(u"BROOK-BOOT-CATALOG-1");
    BrookBootCatalogEntry pair{};
    if (BrookBootCatalogFind(&view, view.active, &pair) &&
        (!view.trial || ConsumeTicket(image, bs, pair.id, view.trial) ||
         ConsumeKeep(image, bs, pair.id, view.trial)) &&
        LoadPair(image, bs, platform, pair, view.trial, kernel, kb, initrd, ib, selected)) {
        if (selectedActive) *selectedActive = true;
        return BootCatalogResult::Loaded;
    }

    FirmwareFile approvals{bs};
    // Dell enables this when its guarded update mount protects the log.
    if (platform == BootCatalogRtx)
        approvals.data = ReadFile(image, bs, u"BOOTAPRV.BIN", &approvals.bytes, BROOK_BOOT_APPROVAL_LIMIT);
    BrookUpdateSize remaining = approvals.bytes / BROOK_BOOT_APPROVAL_BYTES;
    while (BrookBootApprovedFallback(&view, approvals.data, &remaining, &pair)) {
        if (pair.id != view.active && LoadPair(image, bs, platform, pair, 0, kernel, kb, initrd, ib, selected))
            return BootCatalogResult::Loaded;
    }

    uint64_t order = 0, id = 0;
    while (BrookBootCatalogFallback(&view, order, id, &pair)) {
        order = pair.verifiedOrder; id = pair.id;
        if (id != view.active && !BrookBootApprovedDate(approvals.data, approvals.bytes, &pair, platform) &&
            LoadPair(image, bs, platform, pair, 0, kernel, kb, initrd, ib, selected))
            return BootCatalogResult::Loaded;
    }
    return BootCatalogResult::Blocked;
}
}}
