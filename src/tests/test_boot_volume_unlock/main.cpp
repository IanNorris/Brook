#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#undef NULL
#include "boot_volume_console.h"
#include "boot_volume_unlock.h"
#include "recovery_firmware_discovery.h"
#include "volume_key_descriptor.h"
#include "../../kernel/src/boot_volume_key.h"
#include "../test_boot_encryption_measurement/fixture.h"
#include "../../third_party/monocypher/monocypher-ed25519.h"

using namespace brook::bootloader;

namespace brook::bootloader { void BreadcrumbVolume(const char16_t*) {} }

namespace {
constexpr uint64_t Sectors = 100000, DataFirst = 4096, DataSectors = 4096;
constexpr UINT16 Escape = SCAN_ESC;
constexpr uint8_t Vmk[32]{1, 2, 3}, Recovery[32]{5, 4, 3};
const auto KeyEvent = reinterpret_cast<EFI_EVENT>(1), TimerEvent = reinterpret_cast<EFI_EVENT>(2);

struct Fixture {
    Tcg2Fixture tpm{};
    EFI_SYSTEM_TABLE system{};
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL input{};
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL output{};
    EFI_BLOCK_IO_PROTOCOL whole{}, esp{};
    EFI_BLOCK_IO_MEDIA parentMedia{}, espMedia{};
    uint8_t mbr[512]{}, primary[512]{}, backup[512]{}, entries[16384]{};
    brkvol_header header{};
    std::vector<EFI_INPUT_KEY> keys;
    std::u16string printed;
    size_t next = 0;
    bool usb = true;
    unsigned timers = 0, closed = 0, allocated = 0, released = 0;
    static inline Fixture* current = nullptr;

    Fixture(uint8_t volumeUuid = 0x33) {
        assert(!current);
        current = this;
        AttachTcg2Fixture(&tpm);
        system.BootServices = &tpm.bs;
        system.ConIn = &input;
        system.ConOut = &output;
        tpm.bs.CreateEvent = CreateEvent;
        tpm.bs.SetTimer = SetTimer;
        tpm.bs.WaitForEvent = WaitForEvent;
        tpm.bs.CloseEvent = CloseEvent;
        tpm.bs.AllocatePages = Allocate;
        tpm.bs.FreePages = Free;
        input.WaitForKey = KeyEvent;
        input.ReadKeyStroke = ReadKey;
        output.OutputString = Print;
        whole.Media = &parentMedia;
        whole.ReadBlocks = ReadBlocks;
        esp.Media = &espMedia;
        parentMedia.MediaId = 7;
        parentMedia.MediaPresent = TRUE;
        parentMedia.BlockSize = 512;
        parentMedia.ReadOnly = TRUE;
        parentMedia.LastBlock = Sectors - 1;
        espMedia.MediaId = 8;
        espMedia.MediaPresent = TRUE;
        espMedia.LogicalPartition = TRUE;
        espMedia.BlockSize = 512;
        espMedia.LastBlock = 2047;
        MakeGpt();
        uint8_t uuid[16]{volumeUuid};
        assert(brkvol_init_header(&header, uuid, 2 * BRKVOL_COPY_BYTES, BRKVOL_UNIT) == BRKVOL_OK);
        brkvol_slot_spec spec{};
        spec.factors = BRKVOL_F_RECOVERY;
        spec.label = "disposable";
        spec.recovery = Recovery;
        assert(brkvol_build_slot(&header, 0, Vmk, &spec, Rng, nullptr, nullptr) == BRKVOL_OK);
        brkvol_seal_copy(&header, Vmk);
    }

    ~Fixture() {
        assert(timers == closed && allocated == released);
        current = nullptr;
    }

    void Type(char16_t ch) { keys.push_back(EFI_INPUT_KEY{0, static_cast<CHAR16>(ch)}); }
    // The fixture's key as typed: v3 (new keys), v2 or v1 (older keys), or
    // the v1 key re-presented as v2 / v3 by the converter. A typo goes in a v1
    // key, which has no live checks, so it reaches the whole-key check (a v2
    // or v3 typo is refused as typed: test_recovery_key_input, and
    // TypeV3Corrected below).
    enum class Form { V3, V2, V1, V2FromV1, V3FromV1 };
    void KeyText(Form form, char (&text)[BRKVOL_RECOVERY_TEXT]) {
        if (form == Form::V3) {
            brkvol_recovery_encode(Recovery, text);
        } else if (form == Form::V2) {
            char v3[BRKVOL_RECOVERY_TEXT];
            brkvol_recovery_encode(Recovery, v3);
            assert(brkvol_recovery_present_v2(v3, std::strlen(v3), text) == BRKVOL_OK);
            std::memset(v3, 0, sizeof(v3));
        } else {
            char v1[BRKVOL_RECOVERY_V1_TEXT];
            brkvol_recovery_encode_v1(Recovery, v1);
            if (form == Form::V1) std::memcpy(text, v1, sizeof(v1));
            else if (form == Form::V2FromV1) assert(brkvol_recovery_present_v2(v1, std::strlen(v1), text) == BRKVOL_OK);
            else assert(brkvol_recovery_present_v3(v1, std::strlen(v1), text) == BRKVOL_OK);
            std::memset(v1, 0, sizeof(v1));
        }
    }
    void TypeRecovery(bool typo, Form form = Form::V3) {
        char text[BRKVOL_RECOVERY_TEXT];
        if (typo) form = Form::V1;
        KeyText(form, text);
        if (typo) text[2] = text[2] == '0' ? '1' : '0';
        Type(u'R');
        for (const char* p = text; *p; ++p) Type(static_cast<char16_t>(*p));
        Type(u'\r');
        if (typo) Type(u' ');   // dismiss the 60 s failure pause
    }
    // A v3 key typed with a typo in data character `bad` (any data position
    // of group g): the group's last character is refused, the person moves
    // back, fixes the typo, goes to the end and finishes the key.
    void TypeV3Corrected(unsigned bad) {
        char text[BRKVOL_RECOVERY_TEXT];
        KeyText(Form::V3, text);
        std::string c;
        for (const char* p = text; *p; ++p) if (*p != '-') c += *p;
        std::memset(text, 0, sizeof(text));
        const unsigned last = bad / 5 * 5 + 4;
        Type(u'R');
        for (unsigned i = 0; i <= last; ++i)
            Type(static_cast<char16_t>(i == bad ? (c[i] == 'A' ? 'B' : 'A') : c[i]));   // [last] refused
        for (unsigned i = bad; i < last; ++i) keys.push_back(EFI_INPUT_KEY{0x04, 0});   // Left
        Type(static_cast<char16_t>(c[bad]));
        keys.push_back(EFI_INPUT_KEY{0x06, 0});                                        // End
        for (unsigned i = bad == last ? last + 1 : last; i < c.size(); ++i) Type(static_cast<char16_t>(c[i]));
        Type(u'\r');
    }
    void Cancel() { keys.push_back(EFI_INPUT_KEY{Escape, 0}); }

    void MakeGpt() {
        mbr[510] = 0x55; mbr[511] = 0xaa; mbr[450] = 0xee;
        BrookUpdatePut32(mbr + 454, 1);
        BrookUpdatePut32(mbr + 458, Sectors - 1);
        const uint8_t types[2][16] = {
            {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0,0xa0,0xc9,0x3e,0xc9,0x3b},
            {0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4},
        };
        std::memcpy(entries, types[0], 16);
        entries[16] = 0x10;
        BrookUpdatePut64(entries + 32, 2048);
        BrookUpdatePut64(entries + 40, 4095);
        std::memcpy(entries + 128, types[1], 16);
        entries[144] = 0x22;
        BrookUpdatePut64(entries + 160, DataFirst);
        BrookUpdatePut64(entries + 168, DataFirst + DataSectors - 1);
        for (bool last : {false, true}) {
            uint8_t* h = last ? backup : primary;
            std::memcpy(h, "EFI PART", 8);
            BrookUpdatePut32(h + 8, 0x10000);
            BrookUpdatePut32(h + 12, 92);
            BrookUpdatePut64(h + 24, last ? Sectors - 1 : 1);
            BrookUpdatePut64(h + 32, last ? 1 : Sectors - 1);
            BrookUpdatePut64(h + 40, 34);
            BrookUpdatePut64(h + 48, Sectors - 34);
            h[56] = 0x11;
            BrookUpdatePut64(h + 72, last ? Sectors - 33 : 2);
            BrookUpdatePut32(h + 80, 128);
            BrookUpdatePut32(h + 84, 128);
            BrookUpdatePut32(h + 88, brook::StrictCrc32(entries, sizeof(entries)));
            BrookUpdatePut32(h + 16, brook::StrictCrc32(h, 92, true));
        }
    }

    static EFI_STATUS EFIAPI CreateEvent(UINT32, EFI_TPL, EFI_EVENT_NOTIFY, void*, EFI_EVENT* out) {
        ++current->timers;
        *out = TimerEvent;
        return EFI_SUCCESS;
    }
    static EFI_STATUS EFIAPI SetTimer(EFI_EVENT event, EFI_TIMER_DELAY mode, UINT64 time) {
        assert(event == TimerEvent && mode == TimerRelative && (time == 6000000000ull || time == 600000000ull));
        return EFI_SUCCESS;
    }
    static EFI_STATUS EFIAPI WaitForEvent(UINTN count, EFI_EVENT* events, UINTN* out) {
        assert(count == 2 && events[0] == TimerEvent && events[1] == KeyEvent);
        *out = current->next < current->keys.size() ? 1 : 0;
        return EFI_SUCCESS;
    }
    static EFI_STATUS EFIAPI CloseEvent(EFI_EVENT event) {
        assert(event == TimerEvent);
        ++current->closed;
        return EFI_SUCCESS;
    }
    static EFI_STATUS EFIAPI ReadKey(EFI_SIMPLE_TEXT_INPUT_PROTOCOL*, EFI_INPUT_KEY* key) {
        *key = current->keys[current->next++];
        return EFI_SUCCESS;
    }
    static EFI_STATUS EFIAPI Print(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL*, CHAR16* text) {
        for (; *text; ++text) current->printed.push_back(static_cast<char16_t>(*text));
        return EFI_SUCCESS;
    }
    static EFI_STATUS EFIAPI Allocate(EFI_ALLOCATE_TYPE, EFI_MEMORY_TYPE, UINTN pages, EFI_PHYSICAL_ADDRESS* out) {
        void* memory = nullptr;
        if (posix_memalign(&memory, 4096, pages * 4096)) return EFI_OUT_OF_RESOURCES;
        ++current->allocated;
        *out = reinterpret_cast<EFI_PHYSICAL_ADDRESS>(memory);
        return EFI_SUCCESS;
    }
    static EFI_STATUS EFIAPI Free(EFI_PHYSICAL_ADDRESS address, UINTN) {
        ++current->released;
        std::free(reinterpret_cast<void*>(address));
        return EFI_SUCCESS;
    }
    static EFI_STATUS EFIAPI ReadBlocks(EFI_BLOCK_IO_PROTOCOL* self, UINT32 media, EFI_LBA lba,
                                       UINTN bytes, void* out) {
        auto& f = *current;
        assert(self == &f.whole && media == f.parentMedia.MediaId);
        const uint8_t* p = nullptr;
        UINTN length = 512;
        switch (lba) {
        case 0: p = f.mbr; break;
        case 1: p = f.primary; break;
        case Sectors - 1: p = f.backup; break;
        case 2: case Sectors - 33: p = f.entries; length = sizeof(f.entries); break;
        case DataFirst: case DataFirst + BRKVOL_COPY_BYTES / 512:
            p = f.header.raw; length = BRKVOL_COPY_BYTES; break;
        default: assert(false);
        }
        assert(bytes == length);
        std::memcpy(out, p, bytes);
        return EFI_SUCCESS;
    }
    static void Rng(void*, uint8_t* out, size_t bytes) { std::memset(out, 0x42, bytes); }
};

brook::boot_encryption::Authorization Authority(bool legacy = false)
{
    uint8_t seed[32]{1}, secret[64], pub[32];
    uint8_t kernel[32]{1}, initrd[32]{2}, proof[156]{};
    crypto_ed25519_key_pair(secret, pub, seed);
    std::memcpy(proof, legacy ? "BROOK-ENC-BOOT1" : "BROOK-ENC-BOOT2", 16);
    BrookUpdatePut32(proof + 16, 1);
    BrookUpdatePut32(proof + 20, 5);
    const auto shift = legacy ? 0 : 4;
    if (!legacy) BrookUpdatePut32(proof + 24, 1);
    std::memcpy(proof + 24 + shift, kernel, 32);
    std::memcpy(proof + 56 + shift, initrd, 32);
    crypto_ed25519_sign(proof + 88 + shift, secret, proof, 88 + shift);
    return brook::boot_encryption::Verify(proof, 152 + shift, pub, 5, kernel, initrd);
}
} // namespace

// The parent-discovery branch has its own fake device-path fixture. Here the
// real producer uses the returned medium to read both GPT and BRKVOL banks.
namespace brook::bootloader {
bool RecoveryFindFirmwareDisk(EFI_HANDLE, EFI_BOOT_SERVICES*, RecoveryFirmwareDisk& found)
{
    auto& f = *Fixture::current;
    found.whole = &f.whole;
    found.esp = &f.esp;
    found.wholeMedia = &f.parentMedia;
    found.espMedia = &f.espMedia;
    found.wholeMediaId = f.parentMedia.MediaId;
    found.espMediaId = f.espMedia.MediaId;
    found.wholeLast = f.parentMedia.LastBlock;
    found.espLast = f.espMedia.LastBlock;
    found.espPath.partitionNumber = 1;
    found.espPath.first = 2048;
    found.espPath.sectors = 2048;
    found.espPath.guid[0] = 0x10;
    found.espPath.usb = f.usb;
    return true;
}
} // namespace brook::bootloader

int main()
{
    const auto authority = Authority();
#if !defined(BROOK_BOOT_ENCRYPTION_NO_ENROLL)
    // T2f (test_boot_volume_unlock_enroll): first enrollment after a
    // recovery-key unlock fails at the TPM before any header write (here the
    // firmware refuses the first non-PCR_Read command). The human unlock
    // stands: the key is handed off, the cap is extended, nothing is written,
    // and the diagnostic names the step, command and EFI status.
    {
        Fixture f;
        f.tpm.otherResult = EFI_DEVICE_ERROR;
        f.TypeRecovery(false);
        BootUnlockedVolume volume;
        const auto result = UnlockRtxBootVolume(nullptr, &f.system, authority, volume);
        assert(result.status == BootVolumeStatus::Ready && result.humanAuthenticated && result.recoveryKey);
        assert(result.reseal == brook::tpm2::ResealStep::Tpm && !result.enrolled);
        assert(volume.Key() && std::memcmp(volume.Key(), Vmk, sizeof(Vmk)) == 0);
        // Option C context: PCRs read; not TPM-unlocked, not resealed; no log here.
        const auto& context = volume.TpmContext();
        assert(context.version == brook::BootTpmContextVersion && context.bytes == sizeof context);
        assert(context.flags == brook::BootTpmPcrsValid && context.unlockSlot == -1 && !context.eventCount);
        assert(f.tpm.extended == 2 && f.tpm.submitted == 1 && f.tpm.refused == 1);
        const auto& d = result.tpm;
        assert(!d.unlockRan && d.resealRan && d.step == brook::tpm2::ResealStep::Tpm);
        assert(d.volumeError == BRKVOL_E_TPM && d.tpm.status == brook::tpm2::Status::Transport);
        assert(d.tpm.command == brook::tpm2::cc::GetCapability);
        assert(d.fault == TransportFault::Submit && d.faultCommand == brook::tpm2::cc::GetCapability);
        assert(d.efiStatus == EFI_DEVICE_ERROR);
        char text[160];
        FormatTpmDiagnostic(d, text, sizeof(text));
        assert(std::string(text) == "reseal=Tpm err=-10 transport/GetCapability p384=unlisted rng=unused efirng=absent retry=0 "
                                    "xport=submit/GetCapability efi=0x8000000000000007");
        alignas(brook::BootVolumeKeyRecord) uint8_t page[brook::BootVolumeKeyPageBytes];
        assert(WriteBootVolumeKeyRecord(page, volume));
    }
    std::printf("test_boot_volume_unlock_enroll: OK\n");
    return 0;
#endif
    {
        Fixture f;
        BootUnlockedVolume volume;
        const auto legacy = Authority(true);
        assert(legacy.Authorized() && !legacy.AllowsVolumeKeyHandoff());
        assert(UnlockRtxBootVolume(nullptr, &f.system, legacy, volume).status == BootVolumeStatus::Unqualified);
        assert(!f.allocated && !f.tpm.located && !f.timers && !volume.Key());
    }
    {
        Fixture f;
        BootUnlockedVolume volume;
        f.TypeRecovery(true);
        f.TypeRecovery(false);
        const auto result = UnlockRtxBootVolume(nullptr, &f.system, authority, volume);
        assert(result.status == BootVolumeStatus::Ready && result.humanAuthenticated);
        assert(result.reseal == brook::tpm2::ResealStep::NoLocalSlot);
        assert(f.printed.find(u"checksum mismatch") != std::u16string::npos);
        assert(f.tpm.extended == 2 && f.tpm.submitted == 1 && f.timers == 3);   // 2 prompts + 1 pause
        assert(f.printed.find(u"Press any key to try again") != std::u16string::npos);
        assert(f.printed.find(u"Recovery key: ") != std::u16string::npos);
        assert(volume.Key() && std::memcmp(volume.Key(), Vmk, sizeof(Vmk)) == 0);
        assert(volume.Identity().partition == 2 && volume.Identity().first == DataFirst);
        alignas(brook::BootVolumeKeyRecord) uint8_t page[brook::BootVolumeKeyPageBytes];
        assert(WriteBootVolumeKeyRecord(page, volume));
        constexpr uint64_t physical = 0x601000;
        brook::MemoryDescriptor map[3]{{physical - 4096, 3, brook::MemoryType::BootData, 0}};
        brook::BootProtocol boot{};
        boot.memoryMapCount = 1;
        assert(MarkVolumeKeyDescriptor(map, boot.memoryMapCount, 3, physical));
        boot.memoryMap = map;
        boot.magic = brook::BootProtocolMagic;
        boot.version = brook::BootProtocolVersion;
        boot.extensions = brook::BootExtensionTimingMagic;
        boot.timing.flags = brook::BootTimingVolumeKey;
        boot.volumeKey = {physical, brook::BootVolumeKeyPageBytes, 0};
        brook::BootVolumeKeyInbox inbox;
        assert(inbox.Capture(&boot, true, [&](uint64_t address) {
            assert(address == physical);
            return page;
        }) == brook::BootVolumeKeyCapture::Pending);
        for (const auto byte : page) assert(!byte);
        const brook::BootVolumeKeyIdentity identity{2, DataFirst, DataSectors, {0x11}, {0x22}, {0x33}};
        uint8_t captured[32]{};
        assert(inbox.Take(identity, captured) && std::memcmp(captured, Vmk, sizeof(Vmk)) == 0);
        assert(!inbox.Take(identity, captured));
        volume.Clear();
        assert(!volume.Key());
        assert(UnlockRtxBootVolume(nullptr, &f.system, authority, volume).status == BootVolumeStatus::AlreadyAttempted);
        assert(f.tpm.extended == 2);
    }
    // The fixture key's v2 and v3 forms (converted from v1) unlock exactly
    // like the v1 form and freshly encoded v2 / v3 keys: same status, VMK and
    // reseal path.
    for (const auto form : {Fixture::Form::V1, Fixture::Form::V2FromV1, Fixture::Form::V2,
                            Fixture::Form::V3FromV1, Fixture::Form::V3}) {
        Fixture f;
        f.TypeRecovery(false, form);
        BootUnlockedVolume volume;
        const auto result = UnlockRtxBootVolume(nullptr, &f.system, authority, volume);
        assert(result.status == BootVolumeStatus::Ready && result.humanAuthenticated && result.recoveryKey);
        assert(result.reseal == brook::tpm2::ResealStep::NoLocalSlot);
        assert(volume.Key() && std::memcmp(volume.Key(), Vmk, sizeof(Vmk)) == 0);
        assert(f.tpm.extended == 2 && f.tpm.submitted == 1 && f.timers == 1);
        assert(f.printed.find(u"checksum") == std::u16string::npos);
    }
    // v3: a typo in any data position is refused at the end of its own
    // group, live in the prompt (no submit, no failure pause); fixed in place,
    // the key unlocks.
    for (const unsigned bad : {2u, 4u, 6u, 9u, 18u, 31u, 47u, 66u, 69u}) {
        Fixture f;
        f.TypeV3Corrected(bad);
        BootUnlockedVolume volume;
        const auto result = UnlockRtxBootVolume(nullptr, &f.system, authority, volume);
        assert(result.status == BootVolumeStatus::Ready && result.humanAuthenticated && result.recoveryKey);
        assert(volume.Key() && std::memcmp(volume.Key(), Vmk, sizeof(Vmk)) == 0);
        assert(f.timers == 1 && f.printed.find(u"checksum") == std::u16string::npos);
    }
    {
        Fixture f;
        f.TypeRecovery(false);
        f.tpm.capResult = EFI_VOLUME_FULL;
        BootUnlockedVolume volume;
        const auto result = UnlockRtxBootVolume(nullptr, &f.system, authority, volume);
        assert(result.status == BootVolumeStatus::CapFailed && result.humanAuthenticated && !volume.Key());
        alignas(brook::BootVolumeKeyRecord) uint8_t page[brook::BootVolumeKeyPageBytes];
        assert(!WriteBootVolumeKeyRecord(page, volume));
        for (const auto byte : page) assert(!byte);
        assert(f.tpm.extended == 2);
    }
    {
        Fixture f;
        f.tpm.extendResult = EFI_VOLUME_FULL;
        BootUnlockedVolume volume;
        const auto result = UnlockRtxBootVolume(nullptr, &f.system, authority, volume);
        assert(result.status == BootVolumeStatus::MeasurementFailed);
        assert(f.tpm.extended == 1 && !f.tpm.submitted && !f.timers && !volume.Key());
        // The reason names the step and the firmware status (13 Dec).
        const std::u16string why(result.reason);
        assert(why.find(u"(step 3, status 0x") != std::u16string::npos);
        char16_t expected[17];
        for (unsigned i = 0; i < 16; ++i)
            expected[i] = u"0123456789abcdef"[(uint64_t(EFI_VOLUME_FULL) >> (60 - 4 * i)) & 15];
        expected[16] = 0;
        assert(why.find(expected) != std::u16string::npos);
    }
    {
        Fixture f;
        f.Type(u'p');
        f.Type(u's');
        f.Cancel();
        BootUnlockedVolume volume;
        assert(UnlockRtxBootVolume(nullptr, &f.system, authority, volume).status == BootVolumeStatus::Cancelled);
        assert(!volume.Key() && f.tpm.extended == 1 && f.closed == 1);
    }
    {
        Fixture f(0x44);
        BootUnlockedVolume volume;
        assert(UnlockRtxBootVolume(nullptr, &f.system, authority, volume).status == BootVolumeStatus::Unqualified);
        assert(!f.tpm.located && !f.timers && !volume.Key());
    }
    {
        Fixture f;
        f.usb = false;
        BootUnlockedVolume volume;
        assert(UnlockRtxBootVolume(nullptr, &f.system, authority, volume).status == BootVolumeStatus::Unqualified);
        assert(!f.allocated && !f.tpm.located && !f.timers && !volume.Key());
    }
    {
        Fixture f;
        BootCredential credential;
        f.Type(u'p');
        f.Type(u'x');
        f.Type(u'\u00e9');
        f.Type(u'\b');
        f.Type(u'\r');
        assert(ReadBootCredential(&f.system, credential) == BootCredentialStatus::Ready);
        assert(credential.length == 1 && credential.bytes[0] == 'x' && !credential.bytes[1]);
        credential.Clear();
        f.Type(u'p');
        for (unsigned i = 0; i < sizeof(credential.bytes) + 1; ++i) f.Type(u'x');
        assert(ReadBootCredential(&f.system, credential) == BootCredentialStatus::TooLong);
        for (const auto byte : credential.bytes) assert(!byte);
        f.Type(u'p');
        f.Type(u'x');
        assert(ReadBootCredential(&f.system, credential) == BootCredentialStatus::Cancelled);
        for (const auto byte : credential.bytes) assert(!byte);
    }
}
