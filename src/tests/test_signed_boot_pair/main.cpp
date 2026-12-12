#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../../shared/update/signed_boot_pair.h"
#include "../../shared/update/generic_trial_journal.h"
#include "../../bootloader/src/boot_compression.h"
#include "../../bootloader/src/console.h"
#include "../../bootloader/src/fs.h"
#include "../../bootloader/src/generic_signed_boot.h"
#include "../../bootloader/src/memory.h"
#include "../../kernel/src/panic_boot_identity.h"
#include "../../shared/boot_protocol/boot_protocol.h"
#include <Guid/FileInfo.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/PciIo.h>
#include "lz4.h"

namespace {
struct FileRead {
    std::u16string path;
    UINTN limit;
};
std::map<std::u16string, std::vector<uint8_t>> files;
std::vector<FileRead> reads;
std::u16string console;
size_t pages = 0;
size_t expansionAttempts = 0;
bool expansionOom = false;
int imageHandle = 0, espHandle = 0, pciHandle = 0;
EFI_LOADED_IMAGE_PROTOCOL loadedImage{};
EFI_BLOCK_IO_MEDIA media{};
EFI_BLOCK_IO_PROTOCOL block{};
EFI_PCI_IO_PROTOCOL pciIo{};
std::array<uint8_t, 96> path{};
constexpr unsigned SataOffset = 18, HdOffset = SataOffset + 10, EndOffset = HdOffset + 42;
unsigned locateOffset = SataOffset;
bool locateFails = false, locateOutside = false, locationFails = false;
UINTN segment = 0, bus = 0, device = 0x1f, function = 2;
constexpr uint8_t espUuid[]{0x67, 0x45, 0x23, 0x01, 0xab, 0x89, 0xef, 0xcd,
                            0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};

EFI_STATUS EFIAPI HandleProtocol(EFI_HANDLE handle, EFI_GUID* protocol, void** out) {
    constexpr EFI_GUID loadedGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    constexpr EFI_GUID pathGuid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    constexpr EFI_GUID blockGuid = EFI_BLOCK_IO_PROTOCOL_GUID;
    constexpr EFI_GUID pciGuid = EFI_PCI_IO_PROTOCOL_GUID;
    if (handle == &imageHandle && !std::memcmp(protocol, &loadedGuid, sizeof(*protocol))) {
        *out = &loadedImage;
    } else if (handle == &espHandle && !std::memcmp(protocol, &pathGuid, sizeof(*protocol))) {
        *out = path.data();
    } else if (handle == &espHandle && !std::memcmp(protocol, &blockGuid, sizeof(*protocol))) {
        *out = &block;
    } else if (handle == &pciHandle && !std::memcmp(protocol, &pciGuid, sizeof(*protocol))) {
        *out = &pciIo;
    } else {
        return EFI_UNSUPPORTED;
    }
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI LocateDevicePath(EFI_GUID* protocol, EFI_DEVICE_PATH_PROTOCOL** remaining,
                                  EFI_HANDLE* handle) {
    constexpr EFI_GUID pciGuid = EFI_PCI_IO_PROTOCOL_GUID;
    assert(std::memcmp(protocol, &pciGuid, sizeof(*protocol)) == 0);
    if (locateFails) return EFI_NOT_FOUND;
    auto* bytes = reinterpret_cast<uint8_t*>(*remaining);
    assert(std::memcmp(bytes, path.data(), EndOffset + 4) == 0);
    // `path` is mock firmware storage, not the loader's bounded snapshot.
    *remaining = reinterpret_cast<EFI_DEVICE_PATH_PROTOCOL*>(locateOutside ? path.data() + SataOffset
                                                                           : bytes + locateOffset);
    *handle = &pciHandle;
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI GetPciLocation(EFI_PCI_IO_PROTOCOL* pci, UINTN* seg, UINTN* pciBus,
                                 UINTN* dev, UINTN* fun) {
    assert(pci == &pciIo);
    if (locationFails) return EFI_DEVICE_ERROR;
    *seg = segment;
    *pciBus = bus;
    *dev = device;
    *fun = function;
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI ExpandPages(EFI_ALLOCATE_TYPE, EFI_MEMORY_TYPE, UINTN count,
                              EFI_PHYSICAL_ADDRESS* base) {
    assert(count && count <= EFI_SIZE_TO_PAGES(brook::install_boot::PairInitrdMax));
    ++expansionAttempts;
    if (expansionOom) return EFI_OUT_OF_RESOURCES;
    *base = reinterpret_cast<EFI_PHYSICAL_ADDRESS>(new uint8_t[EFI_PAGES_TO_SIZE(count)]);
    ++pages;
    return EFI_SUCCESS;
}

void TestEsp() {
    loadedImage.DeviceHandle = &espHandle;
    block.Media = &media;
    media.MediaPresent = true;
    media.LogicalPartition = true;
    media.BlockSize = 512;
    media.LastBlock = 2047;
    pciIo.GetLocation = GetPciLocation;
    constexpr uint8_t Root[]{2, 1, 12, 0, 0xd0, 0x41, 0x08, 0x0a, 0, 0, 0, 0};
    constexpr uint8_t Pci[]{1, 1, 6, 0, 2, 0x1f};
    constexpr uint8_t Sata[]{3, 0x12, 10, 0, 3, 0, 0xff, 0xff, 0, 0};
    std::copy_n(Root, sizeof(Root), path.begin());
    std::copy_n(Pci, sizeof(Pci), path.begin() + sizeof(Root));
    std::copy_n(Sata, sizeof(Sata), path.begin() + SataOffset);
    path[HdOffset] = 4; path[HdOffset + 1] = 1; path[HdOffset + 2] = 42;
    BrookUpdatePut32(path.data() + HdOffset + 4, 1);
    BrookUpdatePut64(path.data() + HdOffset + 8, 2048);
    BrookUpdatePut64(path.data() + HdOffset + 16, 2048);
    std::copy_n(espUuid, sizeof(espUuid), path.data() + HdOffset + 24);
    path[HdOffset + 40] = 2; path[HdOffset + 41] = 2;
    path[EndOffset] = 0x7f; path[EndOffset + 1] = 0xff; path[EndOffset + 2] = 4;
}
}

namespace {
constexpr char16_t trialPath[] = u"BROOK\\STATE\\TRIAL.BIN";
enum class TrialFault { None, Write, Flush, Verify, Close, Read };
EFI_FILE_PROTOCOL trialRoot{}, trialFile{};
uint64_t trialOffset = 0;
bool trialOutput = false, verifyPending = false;
unsigned trialWrites = 0, trialFlushes = 0, trialOpens = 0;
TrialFault fault = TrialFault::None;

EFI_STATUS EFIAPI TrialInfo(EFI_FILE_PROTOCOL*, EFI_GUID*, UINTN* bytes, void* out) {
    assert(*bytes >= SIZE_OF_EFI_FILE_INFO && files.count(trialPath));
    auto* info = static_cast<EFI_FILE_INFO*>(out);
    info->FileSize = files.at(trialPath).size();
    info->Attribute = 0;
    *bytes = SIZE_OF_EFI_FILE_INFO;
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI TrialPosition(EFI_FILE_PROTOCOL*, UINT64 offset) {
    assert(offset == 0 || offset == 512);
    trialOffset = offset;
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI TrialRead(EFI_FILE_PROTOCOL*, UINTN* count, void* data) {
    assert(*count == 512 && files.at(trialPath).size() == 1024 && !trialOutput);
    if (fault == TrialFault::Read) return EFI_DEVICE_ERROR;
    std::memcpy(data, files.at(trialPath).data() + trialOffset, *count);
    if (fault == TrialFault::Verify && verifyPending)
        static_cast<uint8_t*>(data)[0] ^= 1;
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI TrialWrite(EFI_FILE_PROTOCOL*, UINTN* count, void* data) {
    assert(*count == 512 && files.at(trialPath).size() == 1024 && trialOutput);
    ++trialWrites;
    if (fault == TrialFault::Write) *count = 36;
    std::memcpy(files.at(trialPath).data() + trialOffset, data, *count);
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI TrialFlush(EFI_FILE_PROTOCOL*) {
    assert(trialOutput);
    ++trialFlushes;
    verifyPending = true;
    return fault == TrialFault::Flush ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

EFI_STATUS EFIAPI TrialClose(EFI_FILE_PROTOCOL* file) {
    const bool flushClose = file == &trialFile && trialOutput;
    return flushClose && fault == TrialFault::Close ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

EFI_STATUS EFIAPI TrialOpen(EFI_FILE_PROTOCOL* root, EFI_FILE_PROTOCOL** file, CHAR16* path,
                            UINT64 mode, UINT64 attributes) {
    assert(root == &trialRoot && !attributes && std::u16string(reinterpret_cast<char16_t*>(path)) == trialPath);
    assert(mode == EFI_FILE_MODE_READ || mode == (EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE));
    ++trialOpens;
    if (!files.count(trialPath)) return EFI_NOT_FOUND;
    trialOutput = mode & EFI_FILE_MODE_WRITE;
    trialFile.GetInfo = TrialInfo;
    trialFile.SetPosition = TrialPosition;
    trialFile.Read = TrialRead;
    trialFile.Write = TrialWrite;
    trialFile.Flush = TrialFlush;
    trialFile.Close = TrialClose;
    *file = &trialFile;
    return EFI_SUCCESS;
}
}

namespace brook::bootloader {
EFI_FILE_PROTOCOL* OpenLoadedEspRoot(EFI_HANDLE image, EFI_BOOT_SERVICES*) {
    assert(image == &imageHandle);
    trialRoot.Open = TrialOpen;
    trialRoot.Close = TrialClose;
    return &trialRoot;
}
uint8_t* ReadFile(EFI_HANDLE, EFI_BOOT_SERVICES*, const char16_t* path, UINTN* size,
                  UINTN limit, UINTN prefix, FileReadState* state) {
    assert(prefix == 0); // Generic slots require exact whole-file reads.
    reads.push_back({path, limit});
    auto found = files.find(path);
    if (found == files.end()) {
        if (state) *state = FileReadState::Missing;
        return nullptr;
    }
    const auto& data = found->second;
    if (data.empty() || data.size() > limit) {
        if (state) *state = data.empty() ? FileReadState::Empty : FileReadState::Failed;
        return nullptr;
    }
    if (state) *state = FileReadState::Read;
    *size = data.size();
    auto* result = new uint8_t[*size];
    std::copy(data.begin(), data.end(), result);
    ++pages;
    return result;
}
void FreePages(EFI_BOOT_SERVICES*, EFI_PHYSICAL_ADDRESS address, UINT64) {
    assert(pages > 0);
    --pages;
    delete[] reinterpret_cast<uint8_t*>(address);
}
void ConsolePrint(const char16_t* value) { console += value; }
void ConsolePrintLine(const char16_t* value) { console += value; console += u'\n'; }
void ConsolePrintDec(UINT64 value) {
    for (const auto c : std::to_string(value)) console += static_cast<char16_t>(c);
}
} // namespace brook::bootloader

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

    Manifest Create(PairRole role, const uint8_t* stored, size_t storedBytes, uint32_t flags) const {
        Manifest manifest{};
        std::copy_n(PairMagic, sizeof(PairMagic) - 1, manifest.begin());
        BrookUpdatePut32(manifest.data() + 8, static_cast<uint32_t>(role));
        BrookUpdatePut32(manifest.data() + 12, flags);
        BrookUpdatePut64(manifest.data() + 16, kernel.size());
        BrookUpdatePut64(manifest.data() + 24, storedBytes);
        BrookUpdateHash(kernel.data(), kernel.size(), manifest.data() + 32);
        BrookUpdateHash(stored, storedBytes, manifest.data() + 64);
        if (role == PairRole::Normal) std::copy_n(inventory, sizeof(inventory), manifest.data() + 96);
        Sign(manifest);
        return manifest;
    }

    Manifest Create(PairRole role) const {
        return Create(role, initrd.data(), initrd.size(), 0);
    }

    void SignWrapper(std::vector<uint8_t>& wrapper) const {
        using namespace brook::bootloader;
        BrookUpdateHash(wrapper.data() + BootCompressedPrefixBytes,
                        wrapper.size() - BootCompressedPrefixBytes, wrapper.data() + 32);
        uint8_t message[sizeof(BootCompressionSignDomain) + BootCompressedHeaderBytes];
        std::memcpy(message, BootCompressionSignDomain, sizeof(BootCompressionSignDomain));
        std::memcpy(message + sizeof(BootCompressionSignDomain), wrapper.data(), BootCompressedHeaderBytes);
        crypto_ed25519_sign(wrapper.data() + BootCompressedHeaderBytes, secretKey, message, sizeof(message));
    }

    std::vector<uint8_t> Compress(const std::array<uint8_t,512>& raw) const {
        using namespace brook::bootloader;
        const int bound = LZ4_compressBound(raw.size());
        std::vector<uint8_t> wrapper(BootCompressedPrefixBytes + bound);
        const int stored = LZ4_compress_default(reinterpret_cast<const char*>(raw.data()),
            reinterpret_cast<char*>(wrapper.data() + BootCompressedPrefixBytes), raw.size(), bound);
        assert(stored > 0);
        wrapper.resize(BootCompressedPrefixBytes + stored);
        std::memcpy(wrapper.data(), BROOK_BOOT_COMPRESSED_MAGIC, BROOK_BOOT_COMPRESSED_MAGIC_BYTES);
        BrookUpdatePut32(wrapper.data() + 8, static_cast<uint32_t>(BootPayloadKind::Initrd));
        BrookUpdatePut32(wrapper.data() + 12, 1);
        BrookUpdatePut64(wrapper.data() + 16, raw.size());
        BrookUpdatePut64(wrapper.data() + 24, stored);
        SignWrapper(wrapper);
        return wrapper;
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
    assert(!admitted.InitrdCompressed());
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
    manifest[12] = 2;
    f.Sign(manifest);
    assert(f.Read(manifest, Slot::A, admitted) == ManifestError::Format);
    manifest = f.Create(PairRole::Normal);
    BrookUpdatePut32(manifest.data() + 12, PairInitrdLz4);
    BrookUpdatePut64(manifest.data() + 24, BROOK_BOOT_COMPRESSED_PREFIX_BYTES);
    f.Sign(manifest);
    assert(f.Read(manifest, Slot::A, admitted) == ManifestError::Bounds);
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
    assert(f.Read(f.Create(PairRole::Normal, f.initrd.data(), f.initrd.size(), PairInitrdLz4),
                  Slot::A, admitted) == ManifestError::None);
    assert(admitted.InitrdCompressed() && f.Payloads(admitted) == PayloadError::InitrdFormat);
    std::copy_n(BROOK_BOOT_COMPRESSED_MAGIC, BROOK_BOOT_COMPRESSED_MAGIC_BYTES, f.initrd.begin());
    assert(f.Read(f.Create(PairRole::Normal), Slot::A, admitted) == ManifestError::None);
    assert(f.Payloads(admitted) == PayloadError::InitrdFormat);
}
void FirmwareSelection() {
    using namespace brook::bootloader;
    constexpr auto configFile = u"BROOK.CFG";
    const std::string volumesText =
        "version=1\n[volumes]\nesp=partuuid:01234567-89ab-cdef-0123-456789abcdef\n"
        "data=label:Brook Desktop\n"
        "# Matched boot-policy fixture\n";
    EFI_BOOT_SERVICES services{};
    services.HandleProtocol = HandleProtocol;
    services.LocateDevicePath = LocateDevicePath;
    services.AllocatePages = ExpandPages;
    TestEsp();
    constexpr auto a = u"BROOK\\SLOTS\\A\\";
    constexpr auto b = u"BROOK\\SLOTS\\B\\";
    constexpr auto rescue = u"BROOK\\RECOVERY\\";
    auto put = [](std::u16string name, const auto& data) {
        files[std::move(name)] = {data.begin(), data.end()};
    };
    Fixture f;
    const auto install = [&](const std::u16string& folder, PairRole role, const Fixture* payload = nullptr) {
        const auto& source = payload ? *payload : f;
        put(folder + u"PAIR.SIG", source.Create(role));
        put(folder + u"KERNEL.ELF", source.kernel);
        put(folder + u"INITRD.IMG", source.initrd);
    };
    const Fixture* selectedPayload = &f;
    auto config = [&](std::string value) { put(configFile, volumesText + "[slots]\n" + value); };
    auto boot = [&](bool forceRecovery, bool success, bool expectRecovery = false,
                    bool expectConfig = false, bool expectStorage = true, bool expectRecoveryLog = false) {
        reads.clear();
        console.clear();
        uint8_t* kernel = nullptr;
        uint8_t* initrd = nullptr;
        UINTN kernelSize = 0, initrdSize = 0;
        bool recovery = false;
        brook::BootInstallVolumes volumes{};
        brook::BootInstallPolicy policy{};
        brook::BootInstallAccess access{};
        brook::BootInstallStorage storage{};
        brook::BootInstallRecoveryLog recoveryLog{};
        brook::BootVerifiedKernel verifiedKernel{brook::BootVerifiedKernelVersion,
                                                  sizeof(brook::BootVerifiedKernel), {0xff}};
        assert(LoadGenericSignedBoot(&imageHandle, &services, forceRecovery, kernel, kernelSize,
                                     initrd, initrdSize, recovery, volumes, policy, access, storage,
                                     recoveryLog, verifiedKernel) == success);
        if (success) {
            assert(recovery == expectRecovery && pages == 2);
            assert(kernelSize == f.kernel.size() && initrdSize == f.initrd.size());
            assert(!std::memcmp(kernel, selectedPayload->kernel.data(), kernelSize));
            assert(!std::memcmp(initrd, f.initrd.data(), initrdSize));
            uint8_t digest[32];
            BrookUpdateHash(kernel, kernelSize, digest);
            assert(brook::BootVerifiedKernelValid(verifiedKernel));
            assert(BrookUpdateEqual(verifiedKernel.sha256, digest, sizeof(digest)));
            assert(brook::BootInstallVolumesValid(volumes) == !expectRecovery);
            assert(brook::BootInstallPolicyValid(policy) == !expectRecovery);
            assert(brook::BootInstallAccessValid(access, volumes) == !expectRecovery);
            assert(brook::BootInstallStorageValid(storage) == expectStorage);
            assert(brook::BootInstallRecoveryLogValid(recoveryLog) == expectRecoveryLog);
            if (expectRecoveryLog) {
                assert(expectRecovery && expectStorage && recoveryLog.operatorCount == 1);
                constexpr uint8_t Operator[]{0x71,0x26,0x51,0xf4,0x50,0xba,0x05,0xb6,
                    0x38,0x98,0xb9,0x9e,0xf5,0xf7,0xba,0x45,0x63,0x2e,0x8e,0x25,0x27,0xf7,
                    0xf7,0x15,0xcd,0x67,0x1e,0xc4,0x02,0x4c,0xc5,0x1e};
                assert(std::memcmp(recoveryLog.operatorKeys[0], Operator, sizeof(Operator)) == 0);
            } else {
                assert(recoveryLog.version == 0 && recoveryLog.operatorCount == 0);
            }
            if (expectStorage) {
                assert(storage.segment == segment && storage.bus == bus &&
                       storage.device == device && storage.function == function && storage.port == 3);
                assert(storage.espStartLba == 2048 && storage.espSectors == 2048 &&
                       storage.espBlockSize == 512 && storage.espPartitionNumber == 1);
                assert(std::memcmp(storage.espPartUuid, path.data() + HdOffset + 24, sizeof(espUuid)) == 0);
            }
            if (!expectRecovery) {
                assert(volumes.espStartLba == 2048 && volumes.espSectors == 2048);
                assert(volumes.espBlockSize == 512 && volumes.espPartitionNumber == 1);
                assert(!std::memcmp(volumes.espPartUuid, espUuid, sizeof(espUuid)));
                assert(volumes.dataMatch == brook::BootInstallDataMatch::Label);
                assert(std::strcmp(volumes.dataLabel, "Brook Desktop") == 0);
                assert(brook::BootInstallStorageEspMatches(storage, volumes));
                assert(policy.operatorCount == (expectConfig ? 1 : 0));
                assert(policy.scheduler == (expectConfig ? brook::BootInstallScheduler::Rr
                                                           : brook::BootInstallScheduler::Eevdf));
                assert(access.policy.hasWrite == expectConfig && access.policy.write.count == 0);
                assert(access.policy.removable == (expectConfig ? VolumeMode::ReadOnly : VolumeMode::Write));
                if (expectConfig) {
                    assert(access.policy.none.count == 1 && access.policy.none.uuids[0].bytes[0] == 0x33);
                    assert(std::memcmp(policy.operatorKeys[0], f.publicKey, sizeof(f.publicKey)));
                    const uint8_t firstOperatorByte = 0x71;
                    assert(policy.operatorKeys[0][0] == firstOperatorByte);
                }
            } else {
                assert(policy.operatorCount == 0 && policy.version == 0);
                assert(access.version == 0 && access.policy.hasWrite == 0);
            }
            FreePages(nullptr, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(kernel), kernelSize);
            FreePages(nullptr, reinterpret_cast<EFI_PHYSICAL_ADDRESS>(initrd), initrdSize);
        } else {
            assert(!kernel && !initrd);
            assert(storage.version == 0 && recoveryLog.version == 0);
            assert(verifiedKernel.version == 0 && verifiedKernel.size == 0);
            assert(std::all_of(std::begin(verifiedKernel.sha256), std::end(verifiedKernel.sha256),
                               [](uint8_t byte) { return byte == 0; }));
        }
        assert(pages == 0);
    };
    auto saw = [](const std::u16string& path) {
        return std::any_of(reads.begin(), reads.end(), [&](const FileRead& read) { return read.path == path; });
    };
    install(a, PairRole::Normal);
    install(b, PairRole::Normal);
    install(rescue, PairRole::Recovery);
    config("confirmed=B\ntrial=A\n[operators]\n"
           "key=712651f450ba05b63898b99ef5f7ba45632e8e2527f7f715cd671ec4024cc51e\n"
           "[boot]\nscheduler=rr\n"
           "[access]\nwrite=\nnone=partuuid=67b22f33-9b63-46f4-9b6c-8e2bdb19652f\nremovable=readonly\n");
    boot(false, true, false, true);
    assert(reads.size() == 4 && reads[0].path == configFile &&
           reads[1].path == std::u16string(b) + u"PAIR.SIG");
    assert(reads[1].limit == PairManifestBytes && reads[2].limit == f.kernel.size() &&
           reads[3].limit == f.initrd.size());
    assert(console.find(u"Trial skipped") != std::u16string::npos);
    boot(true, true, true, false, true, true);
    assert(saw(configFile) && !saw(std::u16string(a) + u"PAIR.SIG") &&
           !saw(std::u16string(b) + u"PAIR.SIG"));

    // Trial is a one-shot only with a valid durable journal and a
    // separately verified confirmed pair. The local config is never rewritten.
    config("confirmed=B\ntrial=A\ntrial-id=1\n");
    const auto untouched = files.at(configFile);
    boot(false, true);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && !trialWrites);
    files[trialPath].resize(1024);
    boot(false, true);
    assert(console.find(u"booting trial slot once") != std::u16string::npos);
    assert(trialWrites == 1 && trialFlushes == 1 && files.at(configFile) == untouched);
    const auto firstAttempt = files.at(trialPath);
    brook::BootInstallStorage trialEsp{brook::BootInstallStorageVersion, sizeof(brook::BootInstallStorage),
        brook::BootInstallStorageSata, 2048, 2048, {}, 512, 1, 0, 0, 0x1f, 2, 3, {}};
    std::memcpy(trialEsp.espPartUuid, espUuid, sizeof(espUuid));
    uint8_t journalDigest[32], manifestDigest[32];
    assert(GenericTrialEspDigest(trialEsp, journalDigest));
    const auto& manifest = files.at(std::u16string(a) + u"PAIR.SIG");
    BrookUpdateHash(manifest.data(), manifest.size(), manifestDigest);
    brook::GuardSlotHealth health{};
    assert(brook::GuardSlotDecode(firstAttempt.data(), journalDigest, health) == brook::GuardSlotRecordKind::Valid);
    assert(health.slots[0].generation == 1 && health.slots[0].starts == 1 && !health.slots[1].generation);
    assert(BrookUpdateEqual(health.slots[0].selectorDigest, manifestDigest, sizeof(manifestDigest)));
    boot(false, true);
    assert(console.find(u"trial-id was already used") != std::u16string::npos);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && trialWrites == 1);
    const auto opensBeforeRecovery = trialOpens;
    boot(true, true, true);
    assert(opensBeforeRecovery == trialOpens && trialWrites == 1);

    config("confirmed=B\ntrial=A\ntrial-id=2\n");
    files[std::u16string(a) + u"PAIR.SIG"].back() ^= 1;
    boot(false, true);
    assert(files.at(trialPath) == firstAttempt && trialWrites == 1);
    install(a, PairRole::Normal);
    files[std::u16string(b) + u"PAIR.SIG"].back() ^= 1;
    boot(false, true, true);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && files.at(trialPath) == firstAttempt);
    install(b, PairRole::Normal);

    for (const auto error : {TrialFault::Write, TrialFault::Flush, TrialFault::Verify,
                             TrialFault::Close, TrialFault::Read}) {
        files[trialPath] = firstAttempt;
        verifyPending = false;
        fault = error;
        boot(false, true);
        assert(console.find(u"booting trial slot once") == std::u16string::npos);
        assert(std::equal(firstAttempt.begin(), firstAttempt.begin() + 512, files.at(trialPath).begin()));
    }
    fault = TrialFault::None;
    files[trialPath] = firstAttempt;
    auto& foreign = files.at(trialPath);
    foreign[16] ^= 1; // valid CRC, wrong ESP binding
    BrookUpdatePut32(foreign.data() + brook::GuardSlotCrcOffset, BrookUpdateCrc(foreign.data(), brook::GuardSlotCrcOffset));
    const auto writesAtForeign = trialWrites;
    boot(false, true);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && trialWrites == writesAtForeign);
    files[trialPath] = firstAttempt;
    files.at(trialPath).resize(1023);
    boot(false, true);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && trialWrites == writesAtForeign);
    files[trialPath] = firstAttempt;
    files.at(trialPath)[512] = 0x80; // Any damaged sibling bank refuses trial.
    const auto damaged = files.at(trialPath);
    const auto writesAtDamage = trialWrites;
    boot(false, true);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && files.at(trialPath) == damaged && trialWrites == writesAtDamage);
    files[trialPath] = firstAttempt;
    boot(false, true);
    assert(console.find(u"booting trial slot once") != std::u16string::npos);
    assert(std::equal(firstAttempt.begin(), firstAttempt.begin() + 512, files.at(trialPath).begin()));
    const auto rearmed = files.at(trialPath);
    boot(false, true);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && files.at(trialPath) == rearmed);
    files.erase(trialPath);

    config("confirmed=B\nprevious=A\n[operators]\n");
    files[std::u16string(b) + u"PAIR.SIG"].back() ^= 1;
    boot(false, true);
    assert(!saw(std::u16string(b) + u"KERNEL.ELF") && saw(std::u16string(a) + u"KERNEL.ELF"));

    install(b, PairRole::Normal);
    files[std::u16string(b) + u"INITRD.IMG"][40] ^= 1;
    boot(false, true);
    assert(saw(std::u16string(b) + u"INITRD.IMG") && saw(std::u16string(a) + u"INITRD.IMG"));

    boot(true, true, true);
    assert(saw(configFile) && !saw(std::u16string(a) + u"PAIR.SIG"));

    config("confirmed=B\n");
    install(b, PairRole::Recovery);
    boot(false, true, true);
    assert(!saw(std::u16string(b) + u"KERNEL.ELF"));
    config("confirmed=B\n[operators]\n"
           "key=712651f450ba05b63898b99ef5f7ba45632e8e2527f7f715cd671ec4024cc51e\n");
    boot(false, true, true, false, true, true); // signed normal role refused

    config("confirmed=other\n");
    boot(false, true, true);
    assert(console.find(u"BROOK.CFG:7: invalid value") != std::u16string::npos);
    config("confirmed=B\n[access]\nreadonly=partuuid=01234567-89ab-cdef-0123-456789abcdef\n");
    boot(false, true, true);
    assert(console.find(u"BROOK.CFG:9: access list restricts a system volume") != std::u16string::npos);
    assert(!saw(std::u16string(b) + u"PAIR.SIG"));
    config("confirmed=A\n[operators]\n"
           "key=712651f450ba05b63898b99ef5f7ba45632e8e2527f7f715cd671ec4024cc51e\n"
           "[boot]\nscheduler=invalid\n");
    boot(false, true, true);
    assert(console.find(u"BROOK.CFG:11: invalid value") != std::u16string::npos);
    files.erase(configFile);
    boot(false, true, true);
    assert(console.find(u"BROOK.CFG missing") != std::u16string::npos);

    config("confirmed=A\n");
    path[HdOffset + 24] ^= 1;
    boot(false, true, true);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && console.find(u"ESP does not match") != std::u16string::npos);
    path[HdOffset + 24] ^= 1;
    media.LastBlock = 2048;
    boot(false, true, true, false, false);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && console.find(u"without a storage anchor") != std::u16string::npos);
    media.LastBlock = 2047;
    auto requireUnanchoredRecovery = [&]() {
        boot(false, true, true, false, false);
        assert(!saw(configFile) && !saw(std::u16string(a) + u"PAIR.SIG"));
    };
    path[EndOffset + 1] = 1; // Multi-instance device path.
    requireUnanchoredRecovery();
    path[EndOffset + 1] = 0xff;
    path[SataOffset + 6] = 0; // Not a direct HBA attachment.
    requireUnanchoredRecovery();
    path[SataOffset + 6] = 0xff;
    path[SataOffset + 8] = 1; // Nonzero LUN.
    requireUnanchoredRecovery();
    path[SataOffset + 8] = 0;
    path[SataOffset + 4] = 32;
    requireUnanchoredRecovery();
    path[SataOffset + 4] = 3;
    path[HdOffset + 40] = 1; // Non-GPT HD node.
    requireUnanchoredRecovery();
    path[HdOffset + 40] = 2;
    const auto validPath = path;
    std::copy_backward(path.begin() + HdOffset, path.begin() + EndOffset + 4,
                       path.begin() + EndOffset + 8);
    path[HdOffset] = 3; path[HdOffset + 1] = 0x12; path[HdOffset + 2] = 4; path[HdOffset + 3] = 0;
    requireUnanchoredRecovery(); // Extra messaging node before the partition.
    path = validPath;
    locateFails = true;
    requireUnanchoredRecovery();
    locateFails = false;
    locateOutside = true;
    requireUnanchoredRecovery();
    locateOutside = false;
    locateOffset = HdOffset;
    requireUnanchoredRecovery();
    locateOffset = SataOffset + 1;
    requireUnanchoredRecovery();
    locateOffset = SataOffset;
    locationFails = true;
    requireUnanchoredRecovery();
    locationFails = false;
    function = 3;
    requireUnanchoredRecovery();
    function = 2;
    device = 0x1e;
    requireUnanchoredRecovery();
    device = 0x1f;
    segment = 0x10000;
    requireUnanchoredRecovery();
    segment = 0;
    bus = 0x100;
    requireUnanchoredRecovery();
    bus = 0;
    // GetLocation is the source of the normalized segment and bus.
    segment = 0x1234;
    bus = 7;
    boot(false, true);
    segment = 0;
    bus = 0;
    put(configFile, std::string("version=1\n[volumes]\nesp=path:/dev/sda1\n"));
    boot(false, true, true);
    assert(!saw(std::u16string(a) + u"PAIR.SIG") && console.find(u"BROOK.CFG:3: invalid value") != std::u16string::npos);
    put(configFile, std::string("TARGET=KERNEL.ELF\nUPDATE_SLOTS=1\nRECOVERY_MENU=1\n"));
    put(u"KERNEL.ELF", f.kernel);
    boot(false, true, true);
    assert(!saw(u"KERNEL.ELF") && !saw(std::u16string(a) + u"PAIR.SIG"));
    assert(console.find(u"BROOK.CFG:1: version=1 must precede sections") != std::u16string::npos);

    config("confirmed=A\n");
    const auto compressed = f.Compress(f.initrd);
    const std::u16string aRoot = std::u16string(a) + u"INITRD.IMG";
    const std::u16string aManifest = std::u16string(a) + u"PAIR.SIG";
    auto installCompressed = [&](const auto& wrapper) {
        put(aManifest, f.Create(PairRole::Normal, wrapper.data(), wrapper.size(), PairInitrdLz4));
        put(aRoot, wrapper);
    };
    installCompressed(compressed);
    size_t attempts = expansionAttempts;
    boot(false, true);
    assert(expansionAttempts == attempts + 1 && reads.back().limit == compressed.size());

    auto tampered = compressed;
    tampered.back() ^= 1;
    put(aRoot, tampered);
    attempts = expansionAttempts;
    boot(false, true, true);
    assert(expansionAttempts == attempts);
    assert(console.find(u"manifest does not admit") != std::u16string::npos);

    auto assertRejectedWrapper = [&](const auto& wrapper, bool triesToExpand = false) {
        installCompressed(wrapper);
        const auto previous = expansionAttempts;
        boot(false, true, true);
        assert(expansionAttempts == previous + (triesToExpand ? 1 : 0));
        assert(console.find(u"did not expand to a boot image") != std::u16string::npos);
    };
    auto invalid = compressed;
    invalid[32] ^= 1; // Signed outer wrapper, invalid inner signature.
    assertRejectedWrapper(invalid);
    invalid = compressed;
    BrookUpdatePut64(invalid.data() + 16, PairInitrdMax + 1);
    f.SignWrapper(invalid);
    assertRejectedWrapper(invalid);
    invalid = compressed;
    BrookUpdatePut32(invalid.data() + 8, static_cast<uint32_t>(BootPayloadKind::Kernel));
    f.SignWrapper(invalid);
    assertRejectedWrapper(invalid);
    invalid = compressed;
    invalid.resize(BootCompressedPrefixBytes + 1);
    invalid.back() = 0xf0; // Truncated LZ4 literal length.
    BrookUpdatePut64(invalid.data() + 24, 1);
    f.SignWrapper(invalid);
    assertRejectedWrapper(invalid, true);
    auto badImage = f.initrd;
    badImage[511] = 0;
    assertRejectedWrapper(f.Compress(badImage), true);
    expansionOom = true;
    assertRejectedWrapper(compressed, true);
    expansionOom = false;

    // Recovery releases use the same compression contract with their own role.
    put(std::u16string(rescue) + u"PAIR.SIG",
        f.Create(PairRole::Recovery, compressed.data(), compressed.size(), PairInitrdLz4));
    put(std::u16string(rescue) + u"INITRD.IMG", compressed);
    attempts = expansionAttempts;
    boot(true, true, true);
    assert(expansionAttempts == attempts + 1);

    // Different bytes for each role make a stale digest or a digest for the
    // previous selection visible even when all three signatures are valid.
    Fixture confirmed, trial, recovery;
    confirmed.kernel.back() = 0xb2;
    trial.kernel.back() = 0xa1;
    recovery.kernel.back() = 0xf5;
    install(a, PairRole::Normal, &trial);
    install(b, PairRole::Normal, &confirmed);
    install(rescue, PairRole::Recovery, &recovery);
    config("confirmed=B\ntrial=A\ntrial-id=1\n");
    files[trialPath].assign(1024, 0);
    selectedPayload = &confirmed;
    fault = TrialFault::Flush;
    boot(false, true); // A verified trial that cannot be committed leaves B's identity.
    fault = TrialFault::None;
    files[trialPath].assign(1024, 0);
    selectedPayload = &trial;
    boot(false, true);
    selectedPayload = &confirmed;
    boot(false, true); // Already-attempted trial returns to B's identity.
    config("confirmed=B\ntrial=A\ntrial-id=2\n");
    files[std::u16string(a) + u"KERNEL.ELF"].back() ^= 1;
    boot(false, true); // Same length and valid ELF header fail the signed digest.
    assert(console.find(u"manifest does not admit") != std::u16string::npos);
    files[std::u16string(b) + u"KERNEL.ELF"].back() ^= 1;
    selectedPayload = &recovery;
    boot(false, true, true);
    boot(true, true, true);

    files.clear();
    put(u"KERNEL.ELF", f.kernel);
    put(u"INITRD.IMG", f.initrd);
    boot(false, false);
    assert(!saw(u"KERNEL.ELF") && !saw(u"INITRD.IMG"));
}

void PanicIdentityHandoff() {
    using namespace brook;
    BootProtocol handoff{};
    handoff.magic = BootProtocolMagic;
    handoff.version = BootProtocolVersion;
    handoff.extensions = BootExtensionTimingMagic;
    handoff.timing.flags = BootTimingValid | BootTimingBootStick;
    handoff.bootStick.kernelSha256[0] = 0x7f;
    handoff.verifiedKernel = {BootVerifiedKernelVersion, sizeof(BootVerifiedKernel), {0x42}};
    assert(!BootHasVerifiedKernel(nullptr));
    assert(!BootHasVerifiedKernel(&handoff)); // Old loader cannot attest via BootStick.
    handoff.timing.flags |= BootTimingVerifiedKernel;
    assert(BootHasVerifiedKernel(&handoff));
    handoff.extensions = 0;
    assert(!BootHasVerifiedKernel(&handoff));
    handoff.extensions = BootExtensionTimingMagic;
    handoff.verifiedKernel.size = sizeof(BootVerifiedKernel) - 1;
    assert(!BootHasVerifiedKernel(&handoff));
    handoff.verifiedKernel.size = sizeof(BootVerifiedKernel);
    handoff.verifiedKernel.version++;
    assert(!BootHasVerifiedKernel(&handoff));
    handoff.verifiedKernel.version = BootVerifiedKernelVersion;
    handoff.verifiedKernel.sha256[0] = 0;
    assert(!BootHasVerifiedKernel(&handoff));

    PanicBootIdentity identity;
    uint8_t record[PanicBootIdentity::RecordBytes + 1]{};
    record[sizeof(record) - 1] = 0xef;
    uint8_t boot[16]{};
    assert(!identity.Append(record, sizeof(record)));
    identity.Publish(handoff.verifiedKernel, boot, true);
    handoff.verifiedKernel.sha256[0] = 0x42;
    identity.Publish(handoff.verifiedKernel, boot, true);
    boot[15] = 0x5a;
    identity.Publish(handoff.verifiedKernel, boot, false);
    assert(!identity.Append(record, sizeof(record)));
    identity.Publish(handoff.verifiedKernel, boot, true);
    handoff.verifiedKernel.sha256[0] = boot[15] = 0x33;
    identity.Publish(handoff.verifiedKernel, boot, true);
    assert(!identity.Append(record, PanicBootIdentity::RecordBytes - 1));
    assert(!record[0] && record[sizeof(record) - 1] == 0xef);
    assert(identity.Append(record, sizeof(record)) == PanicBootIdentity::RecordBytes);
    constexpr uint8_t expected[]{0x0c, 0, 0, 0xa3, 52, 0, 0, 0, 1, 0, 0, 0};
    assert(!std::memcmp(expected, record, sizeof(expected)));
    assert(record[27] == 0x5a && record[28] == 0x42 && record[60] == 0xef);
}
} // namespace

int main() {
    InteropAndRole();
    ManifestRefusals();
    PairRefusals();
    FirmwareSelection();
    PanicIdentityHandoff();
    std::puts("signed boot pair: ok");
}
