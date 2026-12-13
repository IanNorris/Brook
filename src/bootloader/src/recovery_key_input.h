#pragma once
// Recovery-key editor (pure; host-tested in src/tests/test_recovery_key_input).
// Crockford base32: 0-9 A-Z without I L O U. Input is case-insensitive; O->0
// and I/L->1; spaces and hyphens are layout and ignored; any other character
// is rejected as it is typed.
//
// Two presentations of the same key material (brkvol_recovery_v2.h): v1
// (56 characters, groups of 4, always starting with '0') and v2 (71
// characters, groups of 5 led by a check character, plus a trailing check;
// always starting with '4'). The first character picks the format.
//
// v2 live checks: a check character that does not match the group it covers
// is refused as it is typed (Action::Rejected, `flash` = the covered group,
// `shake` set), and so is a data edit that contradicts an existing check.
// Enter is refused while any group is wrong or the key is short.
//
// Editing: v1 inserts at the cursor (Backspace/Delete remove and close up;
// the leading '0' goes only when it is the last character left).
// v2 overwrites at the cursor, since every character has a fixed place:
// Backspace deletes at the end and otherwise moves left; Delete removes only
// the last character. Lines are display-only: the key is shown on three lines
// of about equal group counts and the cursor flows across them.
#include <stdint.h>

extern "C" {
#include "../../shared/crypt/brkvol_recovery_v2.h"
}

namespace brook::bootloader::recovery_key {

inline constexpr unsigned V1Chars = BRKVOL_RV1_CHARS, V2Chars = BRKVOL_RV2_CHARS;
inline constexpr unsigned Chars = V2Chars;                                  // buffer size
inline constexpr unsigned DisplayChars = V2Chars + BRKVOL_RV_GROUPS;        // 85: v2 on one line
inline constexpr unsigned Lines = BRKVOL_RV_LINES;
inline constexpr unsigned LineChars = 5 * BRKVOL_RV2_GROUP + 4;             // 29: widest line (v2)

// UEFI scan codes (Uefi spec, SIMPLE_TEXT_INPUT).
enum : uint16_t { ScanRight = 0x03, ScanLeft = 0x04, ScanHome = 0x05, ScanEnd = 0x06,
                  ScanDelete = 0x08, ScanEsc = 0x17 };

enum class Action : uint8_t { None, Changed, Moved, Rejected, Ignored, Submit, Cancel };
enum class Format : uint8_t { Unknown, V1, V2 };

// Typed character -> alphabet character, 0 for layout (space/hyphen), -1 to reject.
inline int Normalize(uint16_t ch)
{
    if (ch == u'\t' || ch == u'\r' || ch == u'\n') return -1;   // not layout here: Enter is a key
    return brkvol_rv_normalize(ch);
}

// Where a character index sits in the three-line layout.
struct Cell {
    unsigned line = 0, column = 0;
};

struct State {
    char text[Chars + 1]{};
    unsigned length = 0, cursor = 0;   // cursor in [0, length]
    int flash = -1;                    // group to flash red after a refusal (-1: none)
    bool shake = false;                // a refusal to animate

    void Clear()
    {
        for (auto& c : text) c = 0;
        length = cursor = 0;
        flash = -1;
        shake = false;
    }

    Format Kind() const
    {
        if (!length) return Format::Unknown;
        return text[0] == BRKVOL_RV2_LEAD0 ? Format::V2 : Format::V1;
    }
    bool V2() const { return Kind() != Format::V1; }   // new keys are v2
    unsigned Total() const { return V2() ? V2Chars : V1Chars; }
    unsigned GroupOf(unsigned i) const { return brkvol_rv_group(V2(), i); }
    unsigned Groups() const { return V2() ? BRKVOL_RV_GROUPS + 1 : BRKVOL_RV_GROUPS; }

    // v2: does the check at position 5g match its group (true when either is
    // not typed yet)?
    bool CheckOk(unsigned g) const
    {
        const unsigned at = BRKVOL_RV2_GROUP * g;
        if (!V2() || at >= length) return true;
        const unsigned want = brkvol_rv2_check(g, g ? text + at - 4 : text);
        return want < 32 && brkvol_rv_alphabet[want] == text[at];
    }
    // Display group g is wrong: its data contradicts the next check, or (g 0)
    // the format lead is wrong.
    bool GroupBad(unsigned g) const
    {
        if (!V2()) return false;
        if (g == 0 && !CheckOk(0)) return true;
        return g < BRKVOL_RV_GROUPS && !CheckOk(g + 1);
    }
    bool AnyBad() const
    {
        for (unsigned g = 0; g < Groups(); ++g)
            if (GroupBad(g)) return true;
        return false;
    }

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
            if (V2() ? cursor + 1 != length : cursor == 0 && length > 1) return Action::Ignored;
            Remove(cursor);
            return Action::Changed;
        case ScanEsc: return Action::Cancel;
        default: return Action::Ignored;
        }
        if (ch == u'\r' || ch == u'\n') return Submit();
        if (ch == u'\b') {
            if (!cursor) return Action::Ignored;
            if (V2() && cursor != length) { --cursor; return Action::Moved; }
            if (!V2() && cursor == 1 && length > 1) return Action::Ignored;   // the format character stays
            Remove(--cursor);
            return Action::Changed;
        }
        if (!ch) return Action::Ignored;
        const int c = Normalize(ch);
        if (c == 0) return Action::Ignored;
        if (c < 0) return Refuse(-1);
        return V2() && (length || c == BRKVOL_RV2_LEAD0) ? PutV2(char(c)) : PutV1(char(c));
    }

    // "XXXX-XXXX-..." on one line (NUL-terminated) and the cursor's column.
    unsigned Display(char (&out)[DisplayChars + 1]) const
    {
        unsigned n = 0, column = 0;
        for (unsigned i = 0; i < length; ++i) {
            if (i && GroupOf(i) != GroupOf(i - 1)) out[n++] = '-';
            if (i == cursor) column = n;
            out[n++] = text[i];
        }
        if (cursor == length) column = n;
        out[n] = 0;
        return column;
    }

    // Three-line layout: groups on lines of about equal counts (5 + 5 + 4).
    // Cell of character index i; i == length gives the cursor's place after
    // the last character (the start of the next group when one is due).
    Cell Place(unsigned i) const
    {
        const bool v2 = V2();
        const unsigned per = v2 ? BRKVOL_RV2_GROUP : BRKVOL_RV1_GROUP;
        if (i >= Total()) {
            Cell last = Place(Total() - 1);
            ++last.column;
            return last;
        }
        const unsigned g = GroupOf(i);
        Cell cell;
        cell.line = brkvol_rv_line(g, BRKVOL_RV_GROUPS);
        unsigned first = g;
        while (first && brkvol_rv_line(first - 1, BRKVOL_RV_GROUPS) == cell.line) --first;
        cell.column = (g - first) * (per + 1) + (i - g * per);
        return cell;
    }

    // Line l of the layout (NUL-terminated, at most LineChars).
    unsigned LineText(unsigned l, char (&out)[LineChars + 1]) const
    {
        unsigned n = 0;
        for (unsigned i = 0; i < length; ++i) {
            const Cell cell = Place(i);
            if (cell.line != l) continue;
            while (n < cell.column && n < LineChars) out[n++] = '-';
            if (n < LineChars) out[n++] = text[i];
        }
        out[n] = 0;
        return n;
    }

    // The fallback text echo on three console rows, each narrower than
    // `columns` (80 fits): "Recovery key: <line 0>  [n/71]" and two indented
    // rows. Rows are padded with spaces to clear the previous text. caretRow
    // and caretColumn locate the cursor. Returns false when the console is too
    // narrow (use TextLine).
    static constexpr unsigned LineMax = 160;
    static constexpr unsigned RowIndent = 14;   // strlen("Recovery key: ")
    bool TextRows(unsigned columns, char (&rows)[Lines][LineMax + 1], unsigned& caretRow,
                  unsigned& caretColumn) const
    {
        unsigned width = columns > 1 ? columns - 1 : 0;
        if (width > LineMax) width = LineMax;
        char count[24];
        const unsigned k = Count(count);
        if (width < RowIndent + LineChars + k) return false;
        for (unsigned l = 0; l < Lines; ++l) {
            unsigned n = 0;
            const char* prefix = l ? "" : "Recovery key: ";
            while (*prefix) rows[l][n++] = *prefix++;
            while (n < RowIndent) rows[l][n++] = ' ';
            char line[LineChars + 1];
            const unsigned m = LineText(l, line);
            for (unsigned i = 0; i < m; ++i) rows[l][n++] = line[i];
            if (l == 0) {
                while (n < RowIndent + LineChars) rows[l][n++] = ' ';
                for (unsigned i = 0; i < k; ++i) rows[l][n++] = count[i];
            }
            while (n < width) rows[l][n++] = ' ';
            rows[l][n] = 0;
            for (auto& c : line) c = 0;
        }
        const Cell at = Place(cursor);
        caretRow = at.line;
        caretColumn = RowIndent + at.column;
        return true;
    }

    // One-line text echo for consoles without cursor positioning, never
    // wider than columns - 1 (a wrapped line makes "\r" redraws scroll: T2e).
    // Full form when it fits; with the large GOP rendering only the count;
    // otherwise a window of the key that keeps the cursor visible.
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
        char count[24];
        const unsigned k = Count(count);
        constexpr char prefix[] = "Recovery key: ";
        constexpr unsigned prefixChars = sizeof(prefix) - 1;
        caret = 0;
        if (prefixChars + shown + k <= width) {
            puts(prefix);
            for (unsigned i = 0; i < shown; ++i) put(display[i]);
            caret = prefixChars + column;
            puts(count);
        } else if (large || width < prefixChars + k + 8) {
            puts(large && width >= 48 ? "Recovery key (see large text):" : "Key:");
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
    // "  [n/71]" plus " group G?" while a group is wrong (1-based for people).
    unsigned Count(char (&out)[24]) const
    {
        unsigned k = 0;
        const auto num = [&](unsigned v) {
            if (v >= 10) out[k++] = char('0' + v / 10);
            out[k++] = char('0' + v % 10);
        };
        out[k++] = ' '; out[k++] = ' '; out[k++] = '[';
        num(length);
        out[k++] = '/';
        num(Total());
        out[k++] = ']';
        int bad = flash;
        for (unsigned g = 0; bad < 0 && g < Groups(); ++g)
            if (GroupBad(g)) bad = int(g);
        if (bad >= 0) {
            for (const char* t = " group "; *t; ++t) out[k++] = *t;
            num(unsigned(bad) + 1);
            out[k++] = '?';
        }
        out[k] = 0;
        return k;
    }

    Action Refuse(int group)
    {
        flash = group;
        shake = true;
        return Action::Rejected;
    }

    Action Submit()
    {
        if (!length) return Action::Ignored;
        if (V2()) {
            for (unsigned g = 0; g < Groups(); ++g)
                if (GroupBad(g)) return Refuse(int(g));
            if (length != V2Chars) return Refuse(int(GroupOf(length)));
        } else if (length != V1Chars) {
            return Refuse(int(GroupOf(length < V1Chars ? length : V1Chars - 1)));
        }
        flash = -1;
        return Action::Submit;
    }

    Action PutV1(char c)
    {
        // The first character picks the format: '0' (v1) or the v2 lead.
        if (cursor == 0 && c != '0') return Refuse(0);
        if (length >= V1Chars) return Refuse(-1);
        for (unsigned i = length; i > cursor; --i) text[i] = text[i - 1];
        text[cursor++] = c;
        text[++length] = 0;
        flash = -1;
        return Action::Changed;
    }

    Action PutV2(char c)
    {
        const unsigned at = cursor;
        if (at == 0 && c != BRKVOL_RV2_LEAD0) return Refuse(0);
        if (at >= V2Chars) return Refuse(-1);
        const char before = text[at];
        const bool append = at == length;
        text[at] = c;
        if (append) text[++length] = 0;
        // A check character must match the group it covers; a data edit must
        // not contradict a check already typed.
        const unsigned g = at / BRKVOL_RV2_GROUP;
        const bool isCheck = brkvol_rv2_is_check(at);
        const unsigned checked = isCheck ? g : g + 1;
        if (!CheckOk(checked)) {
            if (append) text[--length] = 0;
            else text[at] = before;
            return Refuse(isCheck ? (g ? int(g) - 1 : 0) : int(g));
        }
        ++cursor;
        flash = -1;
        return Action::Changed;
    }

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
