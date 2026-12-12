#pragma once
// Recovery-key line editor (pure; host-tested in src/tests/test_recovery_key_input).
// Crockford base32 as brkvol_recovery_encode writes it: 0-9 A-Z without I L O U.
// Input is case-insensitive; O->0 and I/L->1; spaces and hyphens are layout and
// are ignored; any other character is rejected as it is typed. Display groups
// of four with hyphens. Editing: Left/Right, Home/End, Backspace, Delete.
#include <stdint.h>

namespace brook::bootloader::recovery_key {

inline constexpr unsigned Chars = 56;
inline constexpr unsigned DisplayChars = Chars + Chars / 4 - 1;   // 69 with hyphens

// UEFI scan codes (Uefi spec, SIMPLE_TEXT_INPUT).
enum : uint16_t { ScanRight = 0x03, ScanLeft = 0x04, ScanHome = 0x05, ScanEnd = 0x06,
                  ScanDelete = 0x08, ScanEsc = 0x17 };

enum class Action : uint8_t { None, Changed, Moved, Rejected, Ignored, Submit, Cancel };

// Typed character -> alphabet character, 0 for layout (space/hyphen), -1 to reject.
inline int Normalize(uint16_t ch)
{
    if (ch == u' ' || ch == u'-') return 0;
    if (ch >= u'a' && ch <= u'z') ch = uint16_t(ch - u'a' + u'A');
    if (ch == u'O') return '0';
    if (ch == u'I' || ch == u'L') return '1';
    if (ch == u'U') return -1;
    if ((ch >= u'0' && ch <= u'9') || (ch >= u'A' && ch <= u'Z')) return int(ch);
    return -1;
}

struct State {
    char text[Chars + 1]{};
    unsigned length = 0, cursor = 0;   // cursor in [0, length]

    void Clear() { for (auto& c : text) c = 0; length = cursor = 0; }

    Action Key(uint16_t scan, uint16_t ch)
    {
        switch (scan) {
        case 0: break;
        case ScanLeft: if (!cursor) return Action::Ignored; --cursor; return Action::Moved;
        case ScanRight: if (cursor == length) return Action::Ignored; ++cursor; return Action::Moved;
        case ScanHome: cursor = 0; return Action::Moved;
        case ScanEnd: cursor = length; return Action::Moved;
        case ScanDelete:
            if (cursor == length) return Action::Ignored;
            Remove(cursor);
            return Action::Changed;
        case ScanEsc: return Action::Cancel;
        default: return Action::Ignored;
        }
        if (ch == u'\r' || ch == u'\n') return length ? Action::Submit : Action::Ignored;
        if (ch == u'\b') {
            if (!cursor) return Action::Ignored;
            Remove(--cursor);
            return Action::Changed;
        }
        if (!ch) return Action::Ignored;
        const int c = Normalize(ch);
        if (c == 0) return Action::Ignored;
        if (c < 0 || length >= Chars) return Action::Rejected;
        for (unsigned i = length; i > cursor; --i) text[i] = text[i - 1];
        text[cursor++] = char(c);
        text[++length] = 0;
        return Action::Changed;
    }

    // "XXXX-XXXX-..." (NUL-terminated) and the display column of the cursor.
    unsigned Display(char (&out)[DisplayChars + 1]) const
    {
        unsigned n = 0, column = 0;
        for (unsigned i = 0; i < length; ++i) {
            if (i && i % 4 == 0) out[n++] = '-';
            if (i == cursor) column = n;
            out[n++] = text[i];
        }
        if (cursor == length) column = n;
        out[n] = 0;
        return column;
    }

    // The one-line text echo, never wider than columns - 1 so the console
    // never wraps (a wrapped line makes "\r" redraws scroll: T2e on the RTX).
    // Full form: "Recovery key: XXXX-...-XXXX  [n/56]". When it does not fit:
    // with the large GOP rendering only the count is shown; otherwise a
    // window of the key that keeps the cursor visible, marked with '<'/'>'.
    // The line is padded with spaces to clear the previous one. Returns the
    // line length; caret receives the cursor's column in the line.
    static constexpr unsigned LineMax = 160;
    unsigned TextLine(unsigned columns, bool large, char (&out)[LineMax + 1], unsigned& caret) const
    {
        char display[DisplayChars + 1];
        const unsigned column = Display(display);
        unsigned shown = 0;
        while (display[shown]) ++shown;
        unsigned width = columns > 1 ? columns - 1 : 0;
        if (width > LineMax) width = LineMax;
        unsigned n = 0;
        const auto put = [&](char c) { if (n < width) out[n++] = c; };
        const auto puts = [&](const char* t) { while (*t) put(*t++); };
        char count[10];
        unsigned k = 0;
        count[k++] = ' '; count[k++] = '[';
        if (length >= 10) count[k++] = char('0' + length / 10);
        count[k++] = char('0' + length % 10);
        for (const char* t = "/56]"; *t; ++t) count[k++] = *t;
        count[k] = 0;
        constexpr char prefix[] = "Recovery key: ";
        constexpr unsigned prefixChars = sizeof(prefix) - 1;
        caret = 0;
        if (prefixChars + shown + 1 + k <= width) {
            puts(prefix);
            for (unsigned i = 0; i < shown; ++i) put(display[i]);
            caret = prefixChars + column;
            put(' ');
            puts(count);
        } else if (large || width < prefixChars + k + 8) {
            puts(large && width >= 40 ? "Recovery key (see large text):" : "Key:");
            puts(count);
            caret = n;
        } else {
            puts(prefix);
            const unsigned room = width - prefixChars - k - 2;   // key window, '<' and '>' markers
            const unsigned first = column + 1 > room ? column + 1 - room : 0;
            put(first ? '<' : ' ');
            for (unsigned i = first; i < first + room; ++i) put(i < shown ? display[i] : ' ');
            put(first + room < shown ? '>' : ' ');
            caret = prefixChars + 1 + (column - first);
            puts(count);
        }
        while (n < width) out[n++] = ' ';
        out[n] = 0;
        for (auto& c : display) c = 0;
        return n;
    }

private:
    void Remove(unsigned at)
    {
        for (unsigned i = at; i + 1 < length; ++i) text[i] = text[i + 1];
        text[--length] = 0;
    }
};

// 5x7 glyphs for the alphabet and '-' (bit 4 is the left column).
inline const uint8_t* Glyph(char c)
{
    static constexpr char order[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ-";
    static constexpr uint8_t glyphs[][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
        {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
        {0x0E,0x11,0x11,0x11,0x1F,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
        {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C},
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
        {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
        {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}, {0x11,0x12,0x14,0x18,0x14,0x12,0x11},
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x11,0x19,0x15,0x13,0x11,0x11},
        {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D},
        {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E},
        {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
        {0x11,0x11,0x11,0x0A,0x04,0x04,0x04}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
        {0x00,0x00,0x00,0x1F,0x00,0x00,0x00},
    };
    static_assert(sizeof(order) - 1 == sizeof(glyphs) / sizeof(glyphs[0]));
    for (unsigned i = 0; order[i]; ++i)
        if (order[i] == c) return glyphs[i];
    return nullptr;
}

} // namespace brook::bootloader::recovery_key
