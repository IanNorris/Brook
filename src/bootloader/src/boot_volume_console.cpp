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

// The text echo, redrawn in place. With cursor positioning: three rows (the
// key's three display lines, State::TextRows, narrower than 80 columns), at
// the rows reserved when the prompt opened. Without it, or on a console too
// narrow for the rows: one line after a bare CR (State::TextLine keeps it
// narrower than the console, so it never wraps: T2e).
struct RecoveryEcho {
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* out = nullptr;
    unsigned columns = 80;
    INT32 row = -1;
    bool rows = false;

    void Open(EFI_SYSTEM_TABLE* system)
    {
        out = system->ConOut;
        UINTN cols = 0, lines = 0;
        if (out->QueryMode && out->Mode && out->QueryMode(out, UINTN(out->Mode->Mode), &cols, &lines) == EFI_SUCCESS &&
            cols >= 20)
            columns = cols > State::LineMax + 1 ? State::LineMax + 1 : unsigned(cols);
        if (!out->SetCursorPosition || !out->Mode || out->Mode->CursorRow < 0) return;
        char probe[recovery_key::Lines][State::LineMax + 1];
        unsigned r = 0, c = 0;
        State empty;
        rows = empty.TextRows(columns, probe, r, c);
        brook_crypt_wipe(probe, sizeof(probe));
        // Reserve the rows below the prompt (scrolling if at the bottom).
        if (rows && out->OutputString) {
            CHAR16 down[] = {u'\r', u'\n', u'\r', u'\n', 0};
            out->OutputString(out, down);
            row = out->Mode->CursorRow - INT32(recovery_key::Lines - 1);
            if (row < 0) rows = false;
        }
        if (!rows) row = out->Mode->CursorRow;
    }
    void Put(const char* text, unsigned n, bool cr)
    {
        char16_t line[State::LineMax + 2];
        unsigned w = 0;
        if (cr) line[w++] = u'\r';
        for (unsigned i = 0; i < n && i < State::LineMax; ++i) line[w++] = char16_t(text[i]);
        line[w] = 0;
        if (out->OutputString) out->OutputString(out, reinterpret_cast<CHAR16*>(line));
        brook_crypt_wipe(line, sizeof(line));
    }
    void Show(const State& key, bool large)
    {
        if (rows) {
            char text[recovery_key::Lines][State::LineMax + 1];
            unsigned caretRow = 0, caretColumn = 0;
            if (key.TextRows(columns, text, caretRow, caretColumn)) {
                for (unsigned l = 0; l < recovery_key::Lines; ++l) {
                    out->SetCursorPosition(out, 0, UINTN(row) + l);
                    unsigned n = 0;
                    while (text[l][n]) ++n;
                    Put(text[l], n, false);
                }
                out->SetCursorPosition(out, caretColumn, UINTN(row) + caretRow);
                brook_crypt_wipe(text, sizeof(text));
                return;
            }
            brook_crypt_wipe(text, sizeof(text));
        }
        char text[State::LineMax + 1];
        unsigned caret = 0;
        const unsigned n = key.TextLine(columns, large, text, caret);
        const bool placed = row >= 0 && out->SetCursorPosition && out->SetCursorPosition(out, 0, UINTN(row)) == EFI_SUCCESS;
        Put(text, n, !placed);
        if (!large && placed) out->SetCursorPosition(out, caret, UINTN(row));
        brook_crypt_wipe(text, sizeof(text));
    }
    // Leave the cursor below the echo.
    void Close()
    {
        if (rows && row >= 0) out->SetCursorPosition(out, 0, UINTN(row) + recovery_key::Lines - 1);
    }
};

// PC speaker beep through PIT channel 2 (x86_64 only; no-op elsewhere). Port
// I/O cannot hang; port 0x61 is restored as it was found. Host tests define
// BROOK_BOOT_CONSOLE_NO_PORT_IO (a user process may not touch ports).
#if defined(__x86_64__) && !defined(BROOK_BOOT_CONSOLE_NO_PORT_IO)
#define BROOK_BOOT_CONSOLE_PORT_IO 1
#else
#define BROOK_BOOT_CONSOLE_PORT_IO 0
#endif
struct Beeper {
    uint8_t saved = 0;
    bool on = false;
    void Start()
    {
#if BROOK_BOOT_CONSOLE_PORT_IO
        constexpr unsigned divisor = 1193182u / 880u;
        Out(0x43, 0xb6);
        Out(0x42, uint8_t(divisor & 0xff));
        Out(0x42, uint8_t(divisor >> 8));
        saved = In(0x61);
        Out(0x61, uint8_t(saved | 3));
        on = true;
#endif
    }
    void Stop()
    {
#if BROOK_BOOT_CONSOLE_PORT_IO
        if (on) Out(0x61, saved);   // exactly as found
        on = false;
#endif
    }
#if BROOK_BOOT_CONSOLE_PORT_IO
    static void Out(uint16_t port, uint8_t v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port)); }
    static uint8_t In(uint16_t port)
    {
        uint8_t v;
        __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
        return v;
    }
#endif
};

// The key in large 5x7 glyphs on three lines (the same layout as the text
// rows). Groups that fail their check, or the group named by a refusal, are
// red. A refusal shakes the box sideways for about 300 ms.
struct LargeKey {
    EFI_GRAPHICS_OUTPUT_PROTOCOL* gop = nullptr;
    EFI_BOOT_SERVICES* bs = nullptr;
    UINTN x = 0, y = 0, width = 0, height = 0, scale = 0;
    static constexpr UINTN Margin = 2;   // cells each side, room for the shake

    bool Open(EFI_SYSTEM_TABLE* system)
    {
        bs = system->BootServices;
        EFI_GUID guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
        if (!bs->LocateProtocol || !bs->AllocatePool || !bs->FreePool ||
            bs->LocateProtocol(&guid, nullptr, reinterpret_cast<void**>(&gop)) != EFI_SUCCESS || !gop ||
            !gop->Mode || !gop->Mode->Info || !gop->Blt) { gop = nullptr; return false; }
        const UINTN w = gop->Mode->Info->HorizontalResolution, h = gop->Mode->Info->VerticalResolution;
        const UINTN cells = recovery_key::LineChars + 2 * Margin;
        scale = w / (cells * 6);
        if (scale > 8) scale = 8;
        while (scale >= 2 && recovery_key::Lines * 11 * scale * 3 > h) --scale;
        if (scale < 2) { gop = nullptr; return false; }
        width = cells * 6 * scale;
        height = recovery_key::Lines * 11 * scale + 2 * scale;
        x = (w - width) / 2;
        y = h > 3 * height ? h / 2 - height : 0;
        return true;
    }
    void Draw(const State& key, bool cursor, INTN shift = 0)
    {
        if (!gop) return;
        EFI_GRAPHICS_OUTPUT_BLT_PIXEL* pixels = nullptr;
        const UINTN bytes = width * height * sizeof(*pixels);
        if (bs->AllocatePool(EfiLoaderData, bytes, reinterpret_cast<void**>(&pixels)) != EFI_SUCCESS || !pixels)
            return;
        for (UINTN i = 0; i < width * height; ++i) pixels[i] = {0x20, 0x10, 0x10, 0};   // dark backdrop
        const EFI_GRAPHICS_OUTPUT_BLT_PIXEL ink{0xff, 0xff, 0xff, 0}, red{0x30, 0x30, 0xff, 0},
            caret{0x00, 0xd0, 0xff, 0};
        const INTN left = INTN(Margin * 6 * scale) + shift;
        const auto fill = [&](INTN px, UINTN py, UINTN w, UINTN h, EFI_GRAPHICS_OUTPUT_BLT_PIXEL color) {
            for (UINTN r = py; r < py + h && r < height; ++r)
                for (INTN c = px; c < px + INTN(w); ++c)
                    if (c >= 0 && UINTN(c) < width) pixels[r * width + UINTN(c)] = color;
        };
        const auto glyphAt = [&](char ch, recovery_key::Cell cell, EFI_GRAPHICS_OUTPUT_BLT_PIXEL color) {
            const uint8_t* glyph = recovery_key::Glyph(ch);
            if (!glyph) return;
            const UINTN top = (cell.line * 11 + 2) * scale;
            for (unsigned row = 0; row < 7; ++row)
                for (unsigned bit = 0; bit < 5; ++bit)
                    if (glyph[row] & (0x10 >> bit))
                        fill(left + INTN((cell.column * 6 + bit) * scale), top + row * scale, scale, scale, color);
        };
        for (unsigned i = 0; i < key.length; ++i) {
            const unsigned g = key.GroupOf(i);
            const bool bad = int(g) == key.flash || key.GroupBad(g);
            const recovery_key::Cell cell = key.Place(i);
            glyphAt(key.text[i], cell, bad ? red : ink);
            if (i + 1 < key.length && key.GroupOf(i + 1) != g && key.Place(i + 1).line == cell.line) {
                recovery_key::Cell dash = cell;
                ++dash.column;
                glyphAt('-', dash, ink);
            }
        }
        if (cursor) {
            const recovery_key::Cell at = key.Place(key.cursor);
            fill(left + INTN(at.column * 6 * scale), (at.line * 11 + 9) * scale + scale / 2, 5 * scale, scale, caret);
        }
        gop->Blt(gop, pixels, EfiBltBufferToVideo, 0, 0, x, y, width, height, 0);
        brook_crypt_wipe(pixels, bytes);
        bs->FreePool(pixels);
    }
    // About 300 ms: offsets in cells/3 decaying to rest, 40 ms per frame.
    void Shake(const State& key)
    {
        if (!gop || !bs->Stall) return;
        static constexpr int offsets[] = {3, -3, 2, -2, 2, -1, 1, 0};
        for (const int o : offsets) {
            Draw(key, true, INTN(o) * INTN(2 * scale));
            bs->Stall(38000);
        }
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
    BootVolumeMessage(system, u"Recovery key: type all of it, including the first character of each group; "
                              u"hyphens and line breaks are added for you. A wrong group is refused as you "
                              u"type and shown in red. Arrows/Home/End move, Backspace edits, Enter submits.\r\n");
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
        } else if (action == recovery_key::Action::Rejected && key.shake) {
            key.shake = false;
            echo.Show(key, big);
            Beeper beep;
            beep.Start();
            if (big) large.Shake(key);
            else if (system->BootServices->Stall) system->BootServices->Stall(120000);
            beep.Stop();
            large.Draw(key, true);
        }
    }
    echo.Close();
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
