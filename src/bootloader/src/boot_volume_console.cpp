#include "boot_volume_console.h"
#include "crypt/crypt_prims.h"
#include "recovery_key_input.h"
#include "Protocol/GraphicsOutput.h"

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

namespace {

// Ten minutes per attempt: typing 56 characters must not race the timer.
constexpr UINT64 CredentialTimeout = 6000000000ull;   // 100 ns units

using recovery_key::State;

// One text line, redrawn in place: at the row where it started when the
// console can position the cursor, else after a bare CR. State::TextLine keeps
// it narrower than the console, so it never wraps (T2e: an 80-column console
// wrapped the 96-character line and every key press scrolled a new line).
struct RecoveryEcho {
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* out = nullptr;
    unsigned columns = 80;
    INT32 row = -1;

    void Open(EFI_SYSTEM_TABLE* system)
    {
        out = system->ConOut;
        UINTN cols = 0, rows = 0;
        if (out->QueryMode && out->Mode && out->QueryMode(out, UINTN(out->Mode->Mode), &cols, &rows) == EFI_SUCCESS &&
            cols >= 20)
            columns = cols > State::LineMax + 1 ? State::LineMax + 1 : unsigned(cols);
        if (out->SetCursorPosition && out->Mode && out->Mode->CursorRow >= 0) row = out->Mode->CursorRow;
    }
    void Show(const State& key, bool large)
    {
        char text[State::LineMax + 1];
        unsigned caret = 0;
        const unsigned n = key.TextLine(columns, large, text, caret);
        char16_t line[State::LineMax + 2];
        unsigned w = 0;
        const bool placed = row >= 0 && out->SetCursorPosition(out, 0, UINTN(row)) == EFI_SUCCESS;
        if (!placed) line[w++] = u'\r';
        for (unsigned i = 0; i < n; ++i) line[w++] = char16_t(text[i]);
        line[w] = 0;
        if (out->OutputString) out->OutputString(out, reinterpret_cast<CHAR16*>(line));
        if (!large && placed) out->SetCursorPosition(out, caret, UINTN(row));
        brook_crypt_wipe(text, sizeof(text));
        brook_crypt_wipe(line, sizeof(line));
    }
};

struct LargeKey {
    EFI_GRAPHICS_OUTPUT_PROTOCOL* gop = nullptr;
    EFI_BOOT_SERVICES* bs = nullptr;
    UINTN x = 0, y = 0, width = 0, height = 0, scale = 0;

    bool Open(EFI_SYSTEM_TABLE* system)
    {
        bs = system->BootServices;
        EFI_GUID guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
        if (!bs->LocateProtocol || !bs->AllocatePool || !bs->FreePool ||
            bs->LocateProtocol(&guid, nullptr, reinterpret_cast<void**>(&gop)) != EFI_SUCCESS || !gop ||
            !gop->Mode || !gop->Mode->Info || !gop->Blt) { gop = nullptr; return false; }
        const UINTN w = gop->Mode->Info->HorizontalResolution, h = gop->Mode->Info->VerticalResolution;
        const UINTN cells = recovery_key::DisplayChars + 1;
        scale = w / (cells * 6);
        if (scale > 8) scale = 8;
        if (scale < 2) { gop = nullptr; return false; }
        width = cells * 6 * scale;
        height = 11 * scale;
        x = (w - width) / 2;
        y = h > 3 * height ? h / 2 - height : 0;
        return true;
    }
    void Draw(const State& key, bool cursor)
    {
        if (!gop) return;
        EFI_GRAPHICS_OUTPUT_BLT_PIXEL* pixels = nullptr;
        const UINTN bytes = width * height * sizeof(*pixels);
        if (bs->AllocatePool(EfiLoaderData, bytes, reinterpret_cast<void**>(&pixels)) != EFI_SUCCESS || !pixels)
            return;
        for (UINTN i = 0; i < width * height; ++i) pixels[i] = {0x20, 0x10, 0x10, 0};   // dark backdrop
        char display[recovery_key::DisplayChars + 1];
        const unsigned column = key.Display(display);
        const EFI_GRAPHICS_OUTPUT_BLT_PIXEL ink{0xff, 0xff, 0xff, 0}, caret{0x00, 0xd0, 0xff, 0};
        const auto fill = [&](UINTN px, UINTN py, UINTN w, UINTN h, EFI_GRAPHICS_OUTPUT_BLT_PIXEL color) {
            for (UINTN r = py; r < py + h && r < height; ++r)
                for (UINTN c = px; c < px + w && c < width; ++c) pixels[r * width + c] = color;
        };
        for (unsigned i = 0; display[i]; ++i) {
            const uint8_t* glyph = recovery_key::Glyph(display[i]);
            if (!glyph) continue;
            for (unsigned row = 0; row < 7; ++row)
                for (unsigned bit = 0; bit < 5; ++bit)
                    if (glyph[row] & (0x10 >> bit))
                        fill((i * 6 + bit) * scale, (2 + row) * scale, scale, scale, ink);
        }
        if (cursor) fill(column * 6 * scale, 9 * scale + scale / 2, 5 * scale, scale, caret);
        gop->Blt(gop, pixels, EfiBltBufferToVideo, 0, 0, x, y, width, height, 0);
        brook_crypt_wipe(display, sizeof(display));
        brook_crypt_wipe(pixels, bytes);
        bs->FreePool(pixels);
    }
    void Erase()
    {
        if (!gop) return;
        EFI_GRAPHICS_OUTPUT_BLT_PIXEL black{0, 0, 0, 0};
        gop->Blt(gop, &black, EfiBltVideoFill, 0, 0, x, y, width, height, 0);
    }
};

} // namespace

void BootVolumeWaitKey(EFI_SYSTEM_TABLE* system, unsigned seconds)
{
    if (!system || !system->BootServices || !system->ConIn || !system->ConIn->WaitForKey ||
        !system->ConIn->ReadKeyStroke)
        return;
    auto* bs = system->BootServices;
    ConsoleTimer timer{bs};
    if (bs->CreateEvent(EVT_TIMER, TPL_CALLBACK, nullptr, nullptr, &timer.timer) != EFI_SUCCESS || !timer.timer ||
        bs->SetTimer(timer.timer, TimerRelative, UINT64(seconds) * 10000000ull) != EFI_SUCCESS)
        return;
    ClearedKey key;
    (void)WaitKey(system->ConIn, timer, key.key);
}

namespace {
BootCredentialStatus ReadRecoveryKey(EFI_SYSTEM_TABLE* system, const ConsoleTimer& timer, BootCredential& out)
{
    BootVolumeMessage(system, u"Recovery key: type 56 characters; hyphens are added for you. "
                              u"Left/Right/Home/End move, Backspace/Delete edit, Enter submits.\r\n");
    struct WipedState : State { ~WipedState() { Clear(); } } key;
    LargeKey large;
    const bool big = large.Open(system);
    RecoveryEcho echo;
    echo.Open(system);
    echo.Show(key, big);
    large.Draw(key, true);
    ClearedKey input;
    auto result = BootCredentialStatus::Cancelled;
    while (WaitKey(system->ConIn, timer, input.key)) {
        const auto action = key.Key(input.key.ScanCode, input.key.UnicodeChar);
        if (action == recovery_key::Action::Cancel) break;
        if (action == recovery_key::Action::Submit) { result = BootCredentialStatus::Ready; break; }
        if (action == recovery_key::Action::Changed || action == recovery_key::Action::Moved) {
            echo.Show(key, big);
            large.Draw(key, true);
        }
    }
    large.Erase();
    BootVolumeMessage(system, u"\r\n");
    if (result == BootCredentialStatus::Ready) {
        for (unsigned i = 0; i < key.length; ++i) out.bytes[i] = uint8_t(key.text[i]);
        out.length = key.length;
    } else out.Clear();
    return result;
}
} // namespace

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
        !timer.timer || bs->SetTimer(timer.timer, TimerRelative, CredentialTimeout) != EFI_SUCCESS)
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
            break;
        }
    }
    if (out.kind == BootCredentialKind::RecoveryKey) return ReadRecoveryKey(system, timer, out);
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
            bool removed = false;
            while (out.length) {
                const uint8_t old = out.bytes[--out.length];
                out.bytes[out.length] = 0;
                removed = true;
                if ((old & 0xc0) != 0x80) break;
            }
            if (removed) BootVolumeMessage(system, u"\b \b");
            continue;
        }
        if (!ch) continue;
        const auto append = Append(out, ch);
        if (append != BootCredentialStatus::Ready) {
            result = append;
            break;
        }
        BootVolumeMessage(system, u"*");
    }
    BootVolumeMessage(system, u"\r\n");
    if (result != BootCredentialStatus::Ready) out.Clear();
    return result;
}

} // namespace brook::bootloader
