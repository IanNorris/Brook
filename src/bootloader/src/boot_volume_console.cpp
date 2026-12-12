#include "boot_volume_console.h"
#include "crypt/crypt_prims.h"

namespace brook::bootloader {
namespace {

struct ConsoleTimer {
    EFI_BOOT_SERVICES* bs;
    EFI_EVENT timer = nullptr;
    ~ConsoleTimer() { if (timer) bs->CloseEvent(timer); }
};

struct ClearedKey {
    EFI_INPUT_KEY key{};
    ~ClearedKey() { brook_crypt_wipe(&key, sizeof(key)); }
};

bool WaitKey(EFI_SIMPLE_TEXT_INPUT_PROTOCOL* input, const ConsoleTimer& timer, EFI_INPUT_KEY& key)
{
    EFI_EVENT events[]{timer.timer, input->WaitForKey};
    for (;;) {
        UINTN index = 0;
        if (timer.bs->WaitForEvent(2, events, &index) != EFI_SUCCESS || index != 1)
            return false;
        const auto status = input->ReadKeyStroke(input, &key);
        if (status == EFI_SUCCESS) return true;
        if (status != EFI_NOT_READY) return false;
    }
}

BootCredentialStatus Append(BootCredential& out, uint16_t ch)
{
    if (ch < 0x20 || (ch >= 0x7f && ch <= 0x9f) || (ch >= 0xd800 && ch <= 0xdfff))
        return BootCredentialStatus::InvalidCharacter;
    const UINTN count = ch < 0x80 ? 1 : ch < 0x800 ? 2 : 3;
    if (count > sizeof(out.bytes) - out.length)
        return BootCredentialStatus::TooLong;
    if (count == 1) {
        out.bytes[out.length++] = uint8_t(ch);
    } else {
        if (count == 3) out.bytes[out.length++] = uint8_t(0xe0 | (ch >> 12));
        out.bytes[out.length++] = count == 3 ? uint8_t(0x80 | ((ch >> 6) & 63))
                                              : uint8_t(0xc0 | (ch >> 6));
        out.bytes[out.length++] = uint8_t(0x80 | (ch & 63));
    }
    return BootCredentialStatus::Ready;
}

} // namespace

void BootCredential::Clear()
{
    brook_crypt_wipe(bytes, sizeof(bytes));
    length = 0;
}

BootCredential::~BootCredential() { Clear(); }

void BootVolumeMessage(EFI_SYSTEM_TABLE* system, const char16_t* text)
{
    if (system && system->ConOut && system->ConOut->OutputString)
        system->ConOut->OutputString(system->ConOut, reinterpret_cast<CHAR16*>(const_cast<char16_t*>(text)));
}

BootCredentialStatus ReadBootCredential(EFI_SYSTEM_TABLE* system, BootCredential& out)
{
    out.Clear();
    if (!system || !system->BootServices || !system->ConIn || !system->ConOut)
        return BootCredentialStatus::Unavailable;
    auto* bs = system->BootServices;
    auto* input = system->ConIn;
    if (!input->WaitForKey || !input->ReadKeyStroke || !system->ConOut->OutputString ||
        !bs->CreateEvent || !bs->SetTimer || !bs->WaitForEvent || !bs->CloseEvent)
        return BootCredentialStatus::Unavailable;
    ConsoleTimer timer{bs};
    if (bs->CreateEvent(EVT_TIMER, TPL_CALLBACK, nullptr, nullptr, &timer.timer) != EFI_SUCCESS ||
        !timer.timer || bs->SetTimer(timer.timer, TimerRelative, 1200000000ull) != EFI_SUCCESS)
        return BootCredentialStatus::Unavailable;

    BootVolumeMessage(system, u"Encrypted volume: P for passphrase, R for recovery key, Esc to skip.\r\n");
    ClearedKey inputKey;
    for (;;) {
        if (!WaitKey(input, timer, inputKey.key)) return BootCredentialStatus::Cancelled;
        if (inputKey.key.ScanCode == SCAN_ESC) return BootCredentialStatus::Cancelled;
        const auto ch = inputKey.key.UnicodeChar;
        if (ch == u'P' || ch == u'p') {
            out.kind = BootCredentialKind::Passphrase;
            BootVolumeMessage(system, u"Passphrase: ");
            break;
        }
        if (ch == u'R' || ch == u'r') {
            out.kind = BootCredentialKind::RecoveryKey;
            BootVolumeMessage(system, u"Recovery key: ");
            break;
        }
    }
    auto result = BootCredentialStatus::Cancelled;
    while (WaitKey(input, timer, inputKey.key)) {
        if (inputKey.key.ScanCode == SCAN_ESC) break;
        if (inputKey.key.ScanCode) continue;
        const auto ch = inputKey.key.UnicodeChar;
        if (ch == u'\r') {
            if (out.length) result = BootCredentialStatus::Ready;
            break;
        }
        if (ch == u'\b') {
            while (out.length) {
                const uint8_t old = out.bytes[--out.length];
                out.bytes[out.length] = 0;
                if ((old & 0xc0) != 0x80) break;
            }
            continue;
        }
        if (!ch) continue;
        const auto append = Append(out, ch);
        if (append != BootCredentialStatus::Ready) {
            result = append;
            break;
        }
    }
    BootVolumeMessage(system, u"\r\n");
    if (result != BootCredentialStatus::Ready) out.Clear();
    return result;
}

} // namespace brook::bootloader
