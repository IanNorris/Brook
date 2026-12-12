#include "boot_volume_unlock.h"
#include "boot_encryption_measurement.h"
#include "boot_tcg2.h"
#include "boot_volume_console.h"
#include "crypt/crypt_prims.h"
#include "recovery_firmware_discovery.h"
#include "recovery_firmware_reader.h"
#include <Protocol/Rng.h>

namespace brook::bootloader {
namespace {

constexpr uint32_t GptArea = 1024u * 1024;
constexpr uint32_t MaxArgonKib = 1u << 20;
constexpr uint32_t HeaderSectors = BRKVOL_COPY_BYTES / 512;
#if defined(BROOK_BOOT_ENCRYPTION_NO_ENROLL)
constexpr bool BootEnrollTpmOnly = false;
#else
constexpr bool BootEnrollTpmOnly = true;
#endif

struct Scratch {
    uint8_t primary[GptArea], backup[GptArea], bounce[GptArea];
    uint8_t copy[2][BRKVOL_COPY_BYTES];
    brkvol_header header;
};

struct ScratchAllocation {
    EFI_BOOT_SERVICES* bs;
    EFI_PHYSICAL_ADDRESS address = 0;
    static constexpr UINTN Pages = EFI_SIZE_TO_PAGES(sizeof(Scratch));
    ~ScratchAllocation() {
        if (!address) return;
        brook_crypt_wipe(reinterpret_cast<void*>(address), sizeof(Scratch));
        bs->FreePages(address, Pages);
    }
};

uint8_t HexNibble(char ch) { return uint8_t(ch <= '9' ? ch - '0' : ch - 'a' + 10); }

BootEncryptedVolumeIdentity ConfiguredIdentity()
{
    constexpr char text[] = BROOK_BOOT_ENCRYPTION_VOLUME_V1;
    static_assert(sizeof(text) == 137);
    uint8_t bytes[68];
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        bytes[i] = uint8_t(16 * HexNibble(text[i * 2]) + HexNibble(text[i * 2 + 1]));
    BootEncryptedVolumeIdentity id{};
    for (unsigned i = 0; i < 16; ++i) {
        id.diskGuid[i] = bytes[i];
        id.dataGuid[i] = bytes[16 + i];
        id.uuid[i] = bytes[32 + i];
    }
    id.partition = BrookUpdateGet32(bytes + 48);
    id.first = BrookUpdateGet64(bytes + 52);
    id.sectors = BrookUpdateGet64(bytes + 60);
    return id;
}

struct Disk {
    const RecoveryFirmwareDisk& found;
    const BootEncryptedVolumeIdentity& trusted;
    Scratch& scratch;
    RecoveryFirmwareReader<EFI_BLOCK_IO_PROTOCOL> reader;

    bool Stable() const {
        const auto* esp = found.esp->Media;
        const auto* whole = found.whole->Media;
        return esp && esp == found.espMedia && esp->MediaPresent && esp->LogicalPartition &&
            esp->BlockSize == 512 && esp->MediaId == found.espMediaId && esp->IoAlign == found.espAlign &&
            esp->LastBlock == found.espLast && whole && whole == found.wholeMedia &&
            whole->MediaId == found.wholeMediaId && whole->IoAlign == found.wholeAlign &&
            whole->LastBlock == found.wholeLast && reader.Stable();
    }

    bool Qualified() {
        RecoveryDiskIdentity gpt{};
        for (unsigned i = 0; i < 16; ++i) {
            gpt.diskGuid[i] = trusted.diskGuid[i];
            gpt.dataGuid[i] = trusted.dataGuid[i];
            gpt.espGuid[i] = found.espPath.guid[i];
        }
        gpt.espPartitionNumber = found.espPath.partitionNumber;
        gpt.espFirst = found.espPath.first;
        gpt.espLast = found.espPath.first + found.espPath.sectors - 1;
        gpt.dataFirst = trusted.first;
        gpt.dataSectors = trusted.sectors;
        RecoveryDataPartition data{};
        return trusted.partition && !StrictAllZero(trusted.uuid, sizeof(trusted.uuid)) &&
            trusted.sectors >= 2 * HeaderSectors && Stable() &&
            RecoveryReadDataPartition(reader, reader.Sectors(), gpt, scratch.primary, scratch.backup,
                                      GptArea, data, RecoveryTypePolicy{true, true}) &&
            data.number == trusted.partition && Stable();
    }

    bool ReadCopy(unsigned copy, uint8_t* out) {
        return copy < 2 && Stable() && reader.Read(trusted.first + copy * HeaderSectors, HeaderSectors, out) &&
               Stable();
    }

    bool Current() {
        if (!Qualified()) return false;
        for (unsigned copy = 0; copy < 2; ++copy) {
            if (!ReadCopy(copy, scratch.primary) ||
                !brook_crypt_equal(scratch.primary, scratch.copy[copy], BRKVOL_COPY_BYTES)) return false;
        }
        return true;
    }

    static bool WriteCopy(void* context, unsigned copy, const uint8_t* bytes) {
        auto& disk = *static_cast<Disk*>(context);
        auto* whole = disk.found.whole;
        if (copy >= 2 || !whole->WriteBlocks || !disk.Stable() || whole->Media->ReadOnly) return false;
        for (unsigned i = 0; i < BRKVOL_COPY_BYTES; ++i) disk.scratch.bounce[i] = bytes[i];
        return whole->WriteBlocks(whole, disk.found.wholeMediaId, disk.trusted.first + copy * HeaderSectors,
                                  BRKVOL_COPY_BYTES, disk.scratch.bounce) == EFI_SUCCESS && disk.Stable();
    }

    static bool Flush(void* context) {
        const auto& disk = *static_cast<Disk*>(context);
        auto* whole = disk.found.whole;
        return whole->FlushBlocks && disk.Stable() && whole->FlushBlocks(whole) == EFI_SUCCESS &&
               disk.Stable();
    }
};

void* ArgonAllocate(void* context, size_t bytes)
{
    auto* bs = static_cast<EFI_BOOT_SERVICES*>(context);
    if (!bytes || bytes > size_t(MaxArgonKib) * 1024) return nullptr;
    EFI_PHYSICAL_ADDRESS address = 0;
    return bs->AllocatePages(AllocateAnyPages, EfiLoaderData, EFI_SIZE_TO_PAGES(bytes), &address) == EFI_SUCCESS
        ? reinterpret_cast<void*>(address) : nullptr;
}

void ArgonFree(void* context, void* buffer, size_t bytes)
{
    if (!buffer) return;
    brook_crypt_wipe(buffer, bytes);
    auto* bs = static_cast<EFI_BOOT_SERVICES*>(context);
    bs->FreePages(reinterpret_cast<EFI_PHYSICAL_ADDRESS>(buffer), EFI_SIZE_TO_PAGES(bytes));
}

EFI_RNG_PROTOCOL* GetRng(EFI_BOOT_SERVICES* bs)
{
    EFI_GUID guid = EFI_RNG_PROTOCOL_GUID;
    void* rng = nullptr;
    return bs->LocateProtocol && bs->LocateProtocol(&guid, nullptr, &rng) == EFI_SUCCESS
         ? static_cast<EFI_RNG_PROTOCOL*>(rng) : nullptr;
}

bool Random(void* context, uint8_t* out, uint32_t bytes)
{
    auto* rng = static_cast<EFI_RNG_PROTOCOL*>(context);
    return rng && rng->GetRNG && rng->GetRNG(rng, nullptr, bytes, out) == EFI_SUCCESS;
}

class MeasuredTransport final : public tpm2::Transport {
public:
    explicit MeasuredTransport(BootEncryptionMeasurement& measurement) : measurement(measurement) {}

    bool Transact(const uint8_t* command, uint32_t commandBytes, uint8_t* response, uint32_t capacity,
                  uint32_t& responseBytes) override {
        responseBytes = 0;
        if (capacity < 10 || !tpm2::SealCommandAllowed(command, commandBytes)) return false;
        brook_crypt_wipe(response, capacity);
        const uint32_t code = tpm2::GetBe32(command + 6);
        if (code == tpm2::cc::Shutdown || code == tpm2::cc::PcrEvent ||
            !BootTcg2Submit(measurement.UnlockProtocol(), command, commandBytes, response, capacity))
            return false;
        responseBytes = tpm2::GetBe32(response + 2);
        return responseBytes >= 10 && responseBytes <= capacity;
    }

private:
    BootEncryptionMeasurement& measurement;
};

struct WipedTpmClient {
    tpm2::Client client;
    ~WipedTpmClient() { brook_crypt_wipe(&client, sizeof(client)); }
};

bool TpmUnlock(tpm2::Client& client, const brkvol_header& header, uint8_t (&vmk)[32])
{
    bool tpmSlot = false;
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i)
        tpmSlot |= brkvol_slot_active(&header, i) && brkvol_slot_epoch(&header, i) == header.epoch &&
                   brkvol_slot_factors(&header, i) == BRKVOL_F_TPM;
    if (!tpmSlot) return false;
    tpm2::Srk srk;
    if (!client.OpenSrk(srk).Ok()) return false;
    tpm2::UnsealContext context(&client, &srk);
    brkvol_factors factors{};
    factors.exact_factors = BRKVOL_F_TPM;
    factors.tpm_binding = srk.binding;
    factors.tpm_unseal = tpm2::BrkvolTpmUnseal;
    factors.tpm_ctx = &context;
    const bool unlocked = brkvol_unlock(&header, &factors, vmk, nullptr) == BRKVOL_OK;
    const bool flushed = client.FlushContext(srk.handle).Ok();
    if (!unlocked || !flushed) brook_crypt_wipe(vmk, sizeof(vmk));
    return unlocked && flushed;
}

BootVolumeStatus Prompt(EFI_SYSTEM_TABLE* system, Disk& disk,
                        uint8_t (&vmk)[32], tpm2::RecoveryUnlock& recovered)
{
    brkvol_factors memory{};
    memory.argon_alloc = ArgonAllocate;
    memory.argon_free = ArgonFree;
    memory.argon_ctx = system->BootServices;
    memory.argon_max_kib = MaxArgonKib;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        BootCredential input;
        const auto status = ReadBootCredential(system, input);
        if (status == BootCredentialStatus::Cancelled || status == BootCredentialStatus::Unavailable)
            return BootVolumeStatus::Cancelled;
        if (status == BootCredentialStatus::TooLong || status == BootCredentialStatus::InvalidCharacter) {
            BootVolumeMessage(system, u"Credential contains an unsupported character or is too long.\r\n");
            continue;
        }
        if (!disk.Current()) return BootVolumeStatus::MediumChanged;
        const auto kind = input.kind == BootCredentialKind::RecoveryKey
            ? tpm2::RecoveryCredential::RecoveryKey : tpm2::RecoveryCredential::Passphrase;
        recovered = tpm2::UnlockWithCredential(disk.scratch.copy[0], disk.scratch.copy[1], disk.scratch.header,
                                               kind, input.bytes, input.length, memory, vmk);
        input.Clear();
        if (recovered.error == BRKVOL_OK) return BootVolumeStatus::Ready;
        BootVolumeMessage(system, recovered.error == BRKVOL_E_CHECKSUM
            ? u"Recovery key checksum mismatch. Check for a typing error.\r\n"
            : u"Encrypted volume credential refused.\r\n");
    }
    return BootVolumeStatus::CredentialFailed;
}

} // namespace

void BootUnlockedVolume::Clear()
{
    brook_crypt_wipe(vmk, sizeof(vmk));
    identity = {};
    ready = false;
}

BootUnlockedVolume::~BootUnlockedVolume() { Clear(); }

bool WriteBootVolumeKeyRecord(uint8_t* page, const BootUnlockedVolume& volume)
{
    if (!page || reinterpret_cast<uintptr_t>(page) % alignof(BootVolumeKeyRecord)) return false;
    brook_crypt_wipe(page, BootVolumeKeyPageBytes);
    const auto* key = volume.Key();
    if (!key || StrictAllZero(key, 32)) return false;

    auto& record = *reinterpret_cast<BootVolumeKeyRecord*>(page);
    const auto& id = volume.Identity();
    record.magic = BootVolumeKeyMagic;
    record.version = BootVolumeKeyVersion;
    record.bytes = sizeof(record);
    record.partitionNumber = id.partition;
    record.firstLba = id.first;
    record.sectors = id.sectors;
    for (unsigned i = 0; i < 16; ++i) {
        record.diskGuid[i] = id.diskGuid[i];
        record.partitionGuid[i] = id.dataGuid[i];
        record.volumeUuid[i] = id.uuid[i];
    }
    for (unsigned i = 0; i < sizeof(record.vmk); ++i) record.vmk[i] = key[i];
    return true;
}

BootVolumeAttempt UnlockRtxBootVolume(EFI_HANDLE image, EFI_SYSTEM_TABLE* system,
    const boot_encryption::Authorization& authority, BootUnlockedVolume& output)
{
    output.Clear();
    if (output.attempted) return {BootVolumeStatus::AlreadyAttempted};
    output.attempted = true;
    if (!authority.AllowsVolumeKeyHandoff() || !system || !system->BootServices)
        return {BootVolumeStatus::Unqualified};

    auto* bs = system->BootServices;
    const auto trusted = ConfiguredIdentity();
    RecoveryFirmwareDisk found{};
    if (!bs->AllocatePages || !bs->FreePages || !RecoveryFindFirmwareDisk(image, bs, found) || !found.espPath.usb)
        return {BootVolumeStatus::Unqualified};
    EFI_PHYSICAL_ADDRESS address = 0;
    if (bs->AllocatePages(AllocateAnyPages, EfiLoaderData, ScratchAllocation::Pages, &address) != EFI_SUCCESS ||
        !address) return {BootVolumeStatus::Unqualified};
    ScratchAllocation storage{bs, address};
    auto& scratch = *reinterpret_cast<Scratch*>(storage.address);
    Disk disk{found, trusted, scratch, {found.whole, scratch.bounce, GptArea}};
    int selected = -1;
    if (!disk.Qualified() || !disk.ReadCopy(0, scratch.copy[0]) || !disk.ReadCopy(1, scratch.copy[1]) ||
        brkvol_select(scratch.copy[0], scratch.copy[1], &scratch.header, &selected) != BRKVOL_OK ||
        !brook_crypt_equal(scratch.header.uuid, trusted.uuid, sizeof(trusted.uuid)) ||
        !brkvol_writable(&scratch.header) || (scratch.header.flags & BRKVOL_FLAG_REENCRYPT) ||
        !scratch.header.data_bytes || scratch.header.data_offset + scratch.header.data_bytes > trusted.sectors * 512)
        return {BootVolumeStatus::Unqualified};

    BootEncryptionMeasurement measurement;
    if (!measurement.Measure(bs, authority)) return {BootVolumeStatus::MeasurementFailed};
    MeasuredTransport transport(measurement);
    auto* rng = GetRng(bs);
    WipedTpmClient session{{transport, Random, rng}};
    auto& client = session.client;
    uint8_t pcrs[3][tpm2::DigestBytes];
    if (!client.PcrRead(tpm2::DefaultPcrMask, pcrs).Ok()) return {BootVolumeStatus::MeasurementFailed};

    struct TemporaryVmk {
        uint8_t bytes[32]{};
        ~TemporaryVmk() { brook_crypt_wipe(bytes, sizeof(bytes)); }
    } key;
    BootVolumeAttempt result{BootVolumeStatus::Ready};
    if (TpmUnlock(client, scratch.header, key.bytes)) {
        if (!disk.Current()) result.status = BootVolumeStatus::MediumChanged;
    } else {
        tpm2::RecoveryUnlock recovered{};
        const auto prompted = Prompt(system, disk, key.bytes, recovered);
        if (prompted != BootVolumeStatus::Ready) return {prompted};
        result.humanAuthenticated = true;
        if (!disk.Current()) {
            result.status = BootVolumeStatus::MediumChanged;
        } else {
            const tpm2::HeaderWrites writes{&disk, Disk::WriteCopy, Disk::Flush};
            // Ian, 11 Dec: TPM-only is the dev default. A human unlock with no
            // local TPM-only slot enrolls one in a free slot (first enrollment);
            // otherwise the existing slot is resealed to the new measurements.
            // Either way only the two BRKVOL header copies are written, and
            // only transient TPM objects are used.
            const auto resealed = tpm2::ResealTpmOnly(client, scratch.header, recovered, key.bytes,
                                                      Random, rng, writes, BootEnrollTpmOnly);
            result.reseal = resealed.step;
            result.enrolled = resealed.enrolled;
            if (result.reseal != tpm2::ResealStep::Complete && result.reseal != tpm2::ResealStep::NoLocalSlot)
                result.status = BootVolumeStatus::ResealFailed;
        }
    }
    if (!measurement.CapAfterUnlock() || !measurement.CanHandoff()) {
        result.status = BootVolumeStatus::CapFailed;
        return result;
    }
    if (!disk.Stable() && result.status == BootVolumeStatus::Ready)
        result.status = BootVolumeStatus::MediumChanged;
    if (result.status == BootVolumeStatus::Ready) {
        for (unsigned i = 0; i < sizeof(output.vmk); ++i) output.vmk[i] = key.bytes[i];
        output.identity = trusted;
        output.ready = true;
    }
    return result;
}

} // namespace brook::bootloader
