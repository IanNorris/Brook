// Recovery-key line editor: normalisation, rejection as typed, editing, display.
#include "../../bootloader/src/recovery_key_input.h"
#include "../../shared/crypt/brkvol.h"
#include <cassert>
#include <cstring>
#include <string>

using namespace brook::bootloader::recovery_key;

static std::string Shown(const State& s, unsigned* column = nullptr) {
    char out[DisplayChars + 1];
    const unsigned c = s.Display(out);
    if (column) *column = c;
    return out;
}
static void Type(State& s, const char* text) { for (; *text; ++text) s.Key(0, uint16_t(*text)); }

int main() {
    // Normalisation: case-insensitive, O->0, I/L->1, layout ignored, U and others rejected.
    assert(Normalize(u'a') == 'A' && Normalize(u'z') == 'Z' && Normalize(u'7') == '7');
    assert(Normalize(u'o') == '0' && Normalize(u'O') == '0');
    assert(Normalize(u'i') == '1' && Normalize(u'I') == '1' && Normalize(u'l') == '1' && Normalize(u'L') == '1');
    assert(Normalize(u'-') == 0 && Normalize(u' ') == 0);
    assert(Normalize(u'u') == -1 && Normalize(u'U') == -1 && Normalize(u'*') == -1 && Normalize(u'é') == -1);

    State s;
    assert(s.Key(0, u'u') == Action::Rejected && s.length == 0);   // rejected as typed
    assert(s.Key(0, u'\r') == Action::Ignored);                      // nothing to submit
    Type(s, "0754-4kcq ");
    assert(std::string(s.text) == "07544KCQ" && s.cursor == 8 && Shown(s) == "0754-4KCQ");
    assert(s.Key(0, u'#') == Action::Rejected && s.length == 8);

    // Editing at the cursor.
    unsigned column = 0;
    assert(s.Key(ScanLeft, 0) == Action::Moved && s.cursor == 7);
    assert(s.Key(0, u'\b') == Action::Changed && std::string(s.text) == "07544KQ" && s.cursor == 6);
    assert(Shown(s, &column) == "0754-4KQ" && column == 7);           // hyphen counted in the column
    assert(s.Key(0, u'c') == Action::Changed && std::string(s.text) == "07544KCQ" && s.cursor == 7);
    assert(s.Key(ScanHome, 0) == Action::Moved && s.cursor == 0);
    assert(s.Key(0, u'\b') == Action::Ignored && s.Key(ScanLeft, 0) == Action::Ignored);
    assert(s.Key(ScanDelete, 0) == Action::Changed && std::string(s.text) == "7544KCQ");
    assert(s.Key(0, u'o') == Action::Changed && std::string(s.text) == "07544KCQ" && s.cursor == 1);
    assert(s.Key(ScanEnd, 0) == Action::Moved && s.cursor == 8);
    assert(s.Key(ScanDelete, 0) == Action::Ignored && s.Key(ScanRight, 0) == Action::Ignored);
    Shown(s, &column);
    assert(column == 9);
    assert(s.Key(ScanEsc, 0) == Action::Cancel);

    // A real key typed with or without hyphens, any case, decodes; 57th char is refused.
    uint8_t secret[32], decoded[32];
    for (unsigned i = 0; i < 32; ++i) secret[i] = uint8_t(i * 37 + 11);
    char text[BRKVOL_RECOVERY_V1_TEXT];
    brkvol_recovery_encode_v1(secret, text);
    assert(std::strlen(text) == DisplayChars);
    for (const char* p = text; *p; ++p) assert(*p == '-' || Normalize(uint16_t(*p)) == *p);   // encoder alphabet
    for (int form = 0; form < 3; ++form) {
        State k;
        for (const char* p = text; *p; ++p) {
            char c = *p;
            if (form == 1 && c == '-') continue;
            if (form == 2 && c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            k.Key(0, uint16_t(c));
        }
        assert(k.length == Chars && Shown(k) == text);
        assert(k.Key(0, u'7') == Action::Rejected && k.length == Chars);
        assert(k.Key(0, u'\r') == Action::Submit);
        assert(brkvol_recovery_decode(k.text, k.length, decoded) == BRKVOL_OK && !std::memcmp(decoded, secret, 32));
    }
    // Glyphs exist for every display character.
    for (const char* p = "0123456789ABCDEFGHJKMNPQRSTVWXYZ-"; *p; ++p) assert(Glyph(*p));
    assert(!Glyph('I') && !Glyph('L') && !Glyph('O') && !Glyph('U'));
    // T2f: the text echo never reaches the console width, so a CR redraw
    // stays on one line; the caret column points at the cursor.
    {
        State k;
        char line[State::LineMax + 1];
        unsigned caret = 0;
        for (const unsigned columns : {20u, 40u, 80u, 100u, 128u, 200u})
            for (const bool large : {false, true}) {
                State e;
                for (unsigned typed = 0; typed <= Chars; ++typed) {
                    const unsigned n = e.TextLine(columns, large, line, caret);
                    const unsigned width = (columns > State::LineMax ? State::LineMax + 1 : columns) - 1;
                    assert(n == width && std::strlen(line) == n && caret < width);
                    const std::string t(line);
                    const std::string count = "[" + std::to_string(typed) + "/56]";
                    assert(t.find(count) != std::string::npos);
                    if (typed < Chars) e.Key(0, u'A');
                }
            }
        Type(k, "0754");
        // 100 columns: the whole key plus the count fits.
        k.TextLine(100, false, line, caret);
        assert(std::string(line).rfind("Recovery key: 0754  [4/56]", 0) == 0 && caret == 14 + 4);
        // 80 columns without it: a window that follows the cursor.
        for (unsigned i = 4; i < Chars; ++i) k.Key(0, u'B');
        // 80 columns with the large rendering: count only.
        k.TextLine(80, true, line, caret);
        assert(std::string(line).rfind("Recovery key (see large text): [56/56]", 0) == 0);
        k.TextLine(80, false, line, caret);
        std::string t(line);
        assert(t.rfind("Recovery key: <", 0) == 0 && t.find("[56/56]") != std::string::npos);
        assert(t[caret] == ' ' || t[caret] == '>');   // cursor at the end, after the last character
        assert(t[caret - 1] == 'B');
        k.Key(ScanHome, 0);
        k.TextLine(80, false, line, caret);
        t = line;
        assert(t.rfind("Recovery key:  0754-", 0) == 0 && caret == 15 && t[caret] == '0');
        assert(t.find('>') != std::string::npos);
    }
    return 0;
}
