#include "boot_volume_unlock.h"
#include "loader_breadcrumb_efi.h"
#include "boot_encryption_measurement.h"
#include "boot_tcg2.h"
#include "update/pcr4_prediction.h"
#include "boot_volume_console.h"
#include "boot_entropy_mix.h"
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

// Entropy for TPM enrolment secrets, slot nonces and policy-session nonces.
// Every available source is XOR-mixed: EFI_RNG_PROTOCOL, the CPU's RDRAND
// (CPUID-checked, retried per word) and TPM2_GetRandom (read-only, no
// session, through the measured transport with its own buffers). XOR of
// independent sources is at least as unpredictable as the best of them, so
// no single source is trusted alone: secrets (the enrolment secret and slot
// nonces) need two sources, policy-session nonces one.
struct LoaderEntropy {
    EFI_RNG_PROTOCOL* rng = nullptr;
    tpm2::Transport* tpm = nullptr;
    bool tpmBroken = false;          // stop asking after a failed GetRandom
    uint8_t sources = 0;             // sources of the last successful request
    bool failed = false;
    uint64_t rngStatus = 0;          // last GetRNG status
    bool tpmTried = false;
    tpm2::Result tpmResult{};
};

#if defined(__x86_64__)
bool HasRdRand()
{
    uint32_t a = 1, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d) : "c"(0));
    return (c >> 30) & 1;
}

bool RdRand64(uint64_t& value)
{
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        unsigned char ok = 0;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(ok) :: "cc");
        if (ok) return true;
    }
    return false;
}

bool RdRandBytes(uint8_t* out, uint32_t bytes)
{
    if (!HasRdRand()) return false;
    for (uint32_t at = 0; at < bytes;) {
        uint64_t word = 0;
        if (!RdRand64(word)) return false;
        for (unsigned i = 0; i < 8 && at < bytes; ++i, ++at) out[at] = uint8_t(word >> (8 * i));
        word = 0;
    }
    return true;
}
#else
bool RdRandBytes(uint8_t*, uint32_t) { return false; }
#endif

bool ReadEfiRng(void* context, uint8_t* out, uint16_t bytes)
{
    auto& entropy = *static_cast<LoaderEntropy*>(context);
    auto* rng = entropy.rng;
    if (!rng || !rng->GetRNG) return false;
    entropy.rngStatus = rng->GetRNG(rng, nullptr, bytes, out);
    return entropy.rngStatus == EFI_SUCCESS;
}

bool ReadRdRand(void*, uint8_t* out, uint16_t bytes) { return RdRandBytes(out, bytes); }

bool ReadTpmRandom(void* context, uint8_t* out, uint16_t bytes)
{
    auto& entropy = *static_cast<LoaderEntropy*>(context);
    if (!entropy.tpm || entropy.tpmBroken) return false;
    entropy.tpmTried = true;
    entropy.tpmResult = tpm2::GetRandom(*entropy.tpm, out, bytes);
    entropy.tpmBroken = !entropy.tpmResult.Ok();   // do not keep asking a failing TPM
    return entropy.tpmResult.Ok();
}

bool MixEntropy(LoaderEntropy* entropy, uint8_t* out, uint32_t bytes, unsigned minimumSources)
{
    if (!entropy) return false;
    const EntropySourceFn sources[3] = {
        {EntropyEfi, ReadEfiRng, entropy}, {EntropyRdRand, ReadRdRand, nullptr}, {EntropyTpm, ReadTpmRandom, entropy}};
    uint8_t mixed = 0;
    if (!MixEntropySources(sources, 3, out, bytes, minimumSources, mixed)) {
        entropy->failed = true;
        return false;
    }
    entropy->sources = mixed;
    return true;
}

// Policy-session nonces (not secret): any one source.
bool RandomNonce(void* context, uint8_t* out, uint32_t bytes)
{
    return MixEntropy(static_cast<LoaderEntropy*>(context), out, bytes, 1);
}

// Enrolment secrets and slot nonces: at least two independent sources.
bool RandomSecret(void* context, uint8_t* out, uint32_t bytes)
{
    return MixEntropy(static_cast<LoaderEntropy*>(context), out, bytes, 2);
}

class MeasuredTransport final : public tpm2::Transport {
public:
    MeasuredTransport(BootEncryptionMeasurement& measurement, EFI_BOOT_SERVICES* bs)
        : measurement(measurement), bs(bs) {}

    bool Transact(const uint8_t* command, uint32_t commandBytes, uint8_t* response, uint32_t capacity,
                  uint32_t& responseBytes) override {
        responseBytes = 0;
        const uint32_t code = commandBytes >= 10 ? tpm2::GetBe32(command + 6) : 0;
        if (capacity < 10 || !tpm2::SealCommandAllowed(command, commandBytes) || code == tpm2::cc::Shutdown ||
            code == tpm2::cc::PcrEvent)
            return Fault(TransportFault::Allowlist, code);
        brook_crypt_wipe(response, capacity);
        auto* protocol = measurement.UnlockProtocol();
        if (!protocol) return Fault(TransportFault::NoProtocol, code);
        const EFI_STATUS status = BootTcg2SubmitStatus(protocol, command, commandBytes, response, capacity);
        if (status != EFI_SUCCESS) {
            efiStatus = status;
            return Fault(TransportFault::Submit, code);
        }
        responseBytes = tpm2::GetBe32(response + 2);
        if (responseBytes < 10 || responseBytes > capacity) return Fault(TransportFault::Size, code);
        return true;
    }

    void Pause(uint32_t microseconds) override {
        if (bs && bs->Stall) bs->Stall(microseconds);
    }

    void Report(TpmDiagnostic& out) const {
        out.fault = fault;
        out.faultCommand = faultCommand;
        out.efiStatus = efiStatus;
    }

private:
    bool Fault(TransportFault why, uint32_t code) {
        if (code == tpm2::cc::GetRandom) return false;   // reported as tpmrng=
        fault = why;
        faultCommand = code;
        return false;
    }

    BootEncryptionMeasurement& measurement;
    EFI_BOOT_SERVICES* bs;
    TransportFault fault = TransportFault::None;
    uint32_t faultCommand = 0;
    uint64_t efiStatus = 0;
};

struct WipedTpmClient {
    tpm2::Client client;
    ~WipedTpmClient() { brook_crypt_wipe(&client, sizeof(client)); }
};

bool TpmUnlock(tpm2::Client& client, const brkvol_header& header, uint8_t (&vmk)[32], TpmDiagnostic& diagnostic,
               int& slot)
{
    slot = -1;
    bool tpmSlot = false;
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i)
        tpmSlot |= brkvol_slot_active(&header, i) && brkvol_slot_epoch(&header, i) == header.epoch &&
                   brkvol_slot_factors(&header, i) == BRKVOL_F_TPM;
    if (!tpmSlot) return false;
    diagnostic.unlockRan = true;
    tpm2::Srk srk;
    diagnostic.unlock = client.OpenSrk(srk);
    if (!diagnostic.unlock.Ok()) return false;
    tpm2::UnsealContext context(&client, &srk);
    brkvol_factors factors{};
    factors.exact_factors = BRKVOL_F_TPM;
    factors.tpm_binding = srk.binding;
    factors.tpm_unseal = tpm2::BrkvolTpmUnseal;
    factors.tpm_ctx = &context;
    diagnostic.unlockError = brkvol_unlock(&header, &factors, vmk, &slot);
    diagnostic.unlockAttempts = context.attempts;
    diagnostic.unlock = context.last;
    const bool unlocked = diagnostic.unlockError == BRKVOL_OK;
    const auto flushed = client.FlushContext(srk.handle);
    if (unlocked && !flushed.Ok()) diagnostic.unlock = flushed;
    if (!unlocked || !flushed.Ok()) brook_crypt_wipe(vmk, sizeof(vmk));
    return unlocked && flushed.Ok();
}

// Precise, operator-facing reason for a refused credential (CRLF included).
const char16_t* CredentialReason(bool recoveryKey, UINTN typed, int error)
{
    switch (error) {
    case BRKVOL_E_CHECKSUM:
        return u"Recovery key checksum mismatch: a typing error (no key slot was tried).\r\n";
    case BRKVOL_E_FORMAT:
        if (recoveryKey && typed != 56 && typed != 70 && typed != 71)
            return u"Recovery key needs exactly 70 characters (or 71 / 56 for an older key; 0-9 A-Z without I L O U).\r\n";
        return recoveryKey ? u"Recovery key text is not a Brook recovery key (format or version).\r\n"
                           : u"Volume header copies did not validate (format).\r\n";
    case BRKVOL_E_NOMATCH:
        return recoveryKey ? u"This volume has no recovery-key slot.\r\n"
                           : u"This volume has no passphrase slot.\r\n";
    case BRKVOL_E_AUTH:
        return recoveryKey ? u"Recovery key is valid but does not open this volume (wrong key for this header).\r\n"
                           : u"Passphrase does not open this volume.\r\n";
    case BRKVOL_E_TAMPER:
        return u"A key slot opened but the header MAC failed: the volume header is damaged.\r\n";
    case BRKVOL_E_RESOURCE:
        return u"Not enough loader memory for the passphrase check.\r\n";
    case BRKVOL_E_UNSUPPORTED:
        return u"Volume header uses an unsupported version or cipher.\r\n";
    default:
        return u"Encrypted volume credential refused (internal error).\r\n";
    }
}

void Refused(EFI_SYSTEM_TABLE* system, const char16_t* reason, const char16_t* next)
{
    BootVolumeMessage(system, reason);
    BreadcrumbVolume(reason);
    BootVolumeMessage(system, next);
    BootVolumeWaitKey(system, 60);
}

BootVolumeStatus Prompt(EFI_SYSTEM_TABLE* system, Disk& disk,
                        uint8_t (&vmk)[32], tpm2::RecoveryUnlock& recovered, const char16_t*& reason)
{
    brkvol_factors memory{};
    memory.argon_alloc = ArgonAllocate;
    memory.argon_free = ArgonFree;
    memory.argon_ctx = system->BootServices;
    memory.argon_max_kib = MaxArgonKib;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        BootCredential input;
        const auto status = ReadBootCredential(system, input);
        const char16_t* again = attempt < 2 ? u"Press any key to try again (60 s).\r\n"
                                            : u"No tries left. Press any key to continue booting (60 s).\r\n";
        if (status == BootCredentialStatus::Cancelled || status == BootCredentialStatus::Unavailable) {
            reason = status == BootCredentialStatus::Unavailable ? u"No console input for the volume prompt.\r\n"
                                                                 : u"Volume prompt skipped (Esc) or timed out.\r\n";
            return BootVolumeStatus::Cancelled;
        }
        if (status == BootCredentialStatus::TooLong || status == BootCredentialStatus::InvalidCharacter) {
            reason = u"Credential contains an unsupported character or is too long.\r\n";
            Refused(system, reason, again);
            continue;
        }
        if (!disk.Current()) {
            reason = u"The boot disk changed while the prompt was open.\r\n";
            return BootVolumeStatus::MediumChanged;
        }
        const bool recoveryKey = input.kind == BootCredentialKind::RecoveryKey;
        const UINTN typed = input.length;
        const auto kind = input.kind == BootCredentialKind::RecoveryKey
            ? tpm2::RecoveryCredential::RecoveryKey : tpm2::RecoveryCredential::Passphrase;
        recovered = tpm2::UnlockWithCredential(disk.scratch.copy[0], disk.scratch.copy[1], disk.scratch.header,
                                               kind, input.bytes, input.length, memory, vmk);
        input.Clear();
        if (recovered.error == BRKVOL_OK) return BootVolumeStatus::Ready;
        reason = CredentialReason(recoveryKey, typed, recovered.error);
        Refused(system, reason, again);
    }
    return BootVolumeStatus::CredentialFailed;
}

} // namespace

void BootUnlockedVolume::Clear()
{
    brook_crypt_wipe(vmk, sizeof(vmk));
    identity = {};
    tpmContext = {};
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
    BootVolumeAttempt refused{BootVolumeStatus::Unqualified};
    const auto fail = [&](BootVolumeStatus status, const char16_t* why) {
        refused.status = status;
        refused.reason = why;
        return refused;
    };
    if (!authority.AllowsVolumeKeyHandoff() || !system || !system->BootServices)
        return fail(BootVolumeStatus::Unqualified, u"This boot pair is not authorized for a volume key.\r\n");

    auto* bs = system->BootServices;
    const auto trusted = ConfiguredIdentity();
    RecoveryFirmwareDisk found{};
    if (!bs->AllocatePages || !bs->FreePages || !RecoveryFindFirmwareDisk(image, bs, found) || !found.espPath.usb)
        return fail(BootVolumeStatus::Unqualified, u"Boot disk not found as a USB firmware disk.\r\n");
    EFI_PHYSICAL_ADDRESS address = 0;
    if (bs->AllocatePages(AllocateAnyPages, EfiLoaderData, ScratchAllocation::Pages, &address) != EFI_SUCCESS ||
        !address) return fail(BootVolumeStatus::Unqualified, u"No loader memory for the volume header.\r\n");
    ScratchAllocation storage{bs, address};
    auto& scratch = *reinterpret_cast<Scratch*>(storage.address);
    Disk disk{found, trusted, scratch, {found.whole, scratch.bounce, GptArea}};
    int selected = -1;
    if (!disk.Qualified())
        return fail(BootVolumeStatus::Unqualified,
                    u"Disk GPT or partition does not match the loader's pinned descriptor.\r\n");
    if (!disk.ReadCopy(0, scratch.copy[0]) || !disk.ReadCopy(1, scratch.copy[1]))
        return fail(BootVolumeStatus::Unqualified, u"Could not read the volume header copies.\r\n");
    if (brkvol_select(scratch.copy[0], scratch.copy[1], &scratch.header, &selected) != BRKVOL_OK)
        return fail(BootVolumeStatus::Unqualified, u"No valid BRKVOL1 header on the pinned partition.\r\n");
    if (!brook_crypt_equal(scratch.header.uuid, trusted.uuid, sizeof(trusted.uuid)))
        return fail(BootVolumeStatus::Unqualified, u"Volume UUID differs from the loader's pinned descriptor.\r\n");
    if (!brkvol_writable(&scratch.header) || (scratch.header.flags & BRKVOL_FLAG_REENCRYPT) ||
        !scratch.header.data_bytes || scratch.header.data_offset + scratch.header.data_bytes > trusted.sectors * 512)
        return fail(BootVolumeStatus::Unqualified, u"Volume header flags or geometry are not usable.\r\n");

    BootEncryptionMeasurement measurement;
    if (!measurement.Measure(bs, authority)) {
        // "... failed (step S, status 0xNNNNNNNNNNNNNNNN)." for the screen and LOADER.TXT.
        static char16_t why[] = u"TPM measurement of the boot authority failed (step 0, status 0x0000000000000000).\r\n";
        constexpr unsigned stepAt = 51, statusAt = 63;
        static_assert(statusAt + 16 < sizeof why / sizeof why[0]);
        why[stepAt] = char16_t(u'0' + measurement.FailStep() % 10);
        const uint64_t status = measurement.FailStatus();
        for (unsigned i = 0; i < 16; ++i)
            why[statusAt + i] = u"0123456789abcdef"[(status >> (60 - 4 * i)) & 15];
        return fail(BootVolumeStatus::MeasurementFailed, why);
    }
    MeasuredTransport transport(measurement, bs);
    LoaderEntropy entropy;
    entropy.rng = GetRng(bs);
    entropy.tpm = &transport;
    WipedTpmClient session{{transport, RandomNonce, &entropy}};
    auto& client = session.client;
    uint8_t pcrs[3][tpm2::DigestBytes];
    if (!client.PcrRead(tpm2::DefaultPcrMask, pcrs).Ok())
        return fail(BootVolumeStatus::MeasurementFailed, u"TPM PCR read failed.\r\n");
    // Option C: the pre-cap PCRs (4, 7, 12 ascending) and this boot's PCR 4
    // events, for a kernel pre-seal to a staged loader. No secrets.
    BootTpmContext context{};
    context.version = BootTpmContextVersion;
    context.bytes = sizeof(context);
    context.unlockSlot = -1;
    for (unsigned i = 0; i < 32; ++i) {
        context.pcr4[i] = pcrs[0][i];
        context.pcr7[i] = pcrs[1][i];
        context.pcr12[i] = pcrs[2][i];
    }
    context.flags = BootTpmPcrsValid;
    {
        const UINT8* log = nullptr;
        UINT64 last = 0;
        int truncated = 0;
        if (BootTcg2EventLog(BootTcg2Find(bs), &log, &last, &truncated) && !truncated) {
            pcr4::Event events[BootTpmContextEvents];
            unsigned count = 0;
            // Bound: the last entry starts at `last`; no entry here exceeds 64 KiB.
            const auto status = pcr4::ReadPcrEvents(log, last + 65536, 4, events, BootTpmContextEvents, count, last);
            context.logStatus = uint32_t(status);
            if (status == pcr4::LogError::None) {
                context.eventCount = count;
                for (unsigned e = 0; e < count; ++e) {
                    context.events[e].type = events[e].type;
                    for (unsigned i = 0; i < 32; ++i) context.events[e].sha256[i] = events[e].sha256[i];
                }
                context.flags |= BootTpmEventsValid;
            }
        } else {
            context.logStatus = truncated ? 100 : 101;
        }
    }

    struct TemporaryVmk {
        uint8_t bytes[32]{};
        ~TemporaryVmk() { brook_crypt_wipe(bytes, sizeof(bytes)); }
    } key;
    BootVolumeAttempt result{BootVolumeStatus::Ready};
    const auto report = [&] {
        transport.Report(result.tpm);
        result.tpm.entropySources = entropy.sources;
        result.tpm.entropyFailed = entropy.failed;
        result.tpm.efiRngLocated = entropy.rng != nullptr;
        result.tpm.efiRngStatus = entropy.rngStatus;
        result.tpm.tpmRngTried = entropy.tpmTried;
        result.tpm.tpmRng = entropy.tpmResult;
        result.tpm.retries = client.Retries();
    };
    int tpmSlot = -1;
    if (TpmUnlock(client, scratch.header, key.bytes, result.tpm, tpmSlot)) {
        context.flags |= BootTpmUnlockedByTpm;
        context.unlockSlot = tpmSlot;
        if (!disk.Current()) result.status = BootVolumeStatus::MediumChanged;
    } else {
        tpm2::RecoveryUnlock recovered{};
        const char16_t* why = u"Encrypted volume credential refused.\r\n";
        const auto prompted = Prompt(system, disk, key.bytes, recovered, why);
        if (prompted != BootVolumeStatus::Ready) return fail(prompted, why);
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
            result.recoveryKey = recovered.slot >= 0 &&
                brkvol_slot_factors(&scratch.header, unsigned(recovered.slot)) == BRKVOL_F_RECOVERY;
            const auto resealed = tpm2::ResealTpmOnly(client, scratch.header, recovered, key.bytes,
                                                      RandomSecret, &entropy, writes, BootEnrollTpmOnly);
            result.reseal = resealed.step;
            result.enrolled = resealed.enrolled;
            if (resealed.step == tpm2::ResealStep::Complete) {
                context.flags |= BootTpmResealed;
                context.unlockSlot = resealed.slot;
            }
            result.tpm.resealRan = true;
            result.tpm.step = resealed.step;
            result.tpm.volumeError = resealed.volumeError;
            result.tpm.tpm = resealed.tpm;
            result.tpm.p384Listed = client.SrkP384Listed();
            result.tpm.p384 = client.SrkP384Attempt();
            // T2f: Preconditions, Tpm and BuildSlot fail before any header
            // byte is written, so the human unlock stands and the key is
            // handed off (no TPM-only slot this boot). Only a write or flush
            // that may have half-landed keeps the volume locked.
            if (result.reseal != tpm2::ResealStep::Complete && result.reseal != tpm2::ResealStep::NoLocalSlot &&
                !ResealFailedBeforeWrite(result.reseal)) {
                result.status = BootVolumeStatus::ResealFailed;
                result.reason = u"Unlocked, but writing the TPM-only slot failed.\r\n";
            }
        }
    }
    report();
    if (!measurement.CapAfterUnlock() || !measurement.CanHandoff()) {
        result.status = BootVolumeStatus::CapFailed;
        result.reason = u"TPM PCR cap after unlock could not be confirmed.\r\n";
        return result;
    }
    if (!disk.Stable() && result.status == BootVolumeStatus::Ready)
        result.status = BootVolumeStatus::MediumChanged;
    if (result.status == BootVolumeStatus::Ready) {
        for (unsigned i = 0; i < sizeof(output.vmk); ++i) output.vmk[i] = key.bytes[i];
        output.identity = trusted;
        output.tpmContext = context;
        output.ready = true;
    }
    return result;
}

} // namespace brook::bootloader
