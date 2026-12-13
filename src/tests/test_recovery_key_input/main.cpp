// Recovery-key editor: normalisation, rejection as typed, editing, display,
// v3 and v2 live checks (detection keystroke for every single error) and the
// three-line layout.
#include "../../bootloader/src/recovery_key_input.h"
#include "../../shared/crypt/brkvol.h"
#include <cassert>
#include <cstring>
#include <string>
#include <vector>
#include <cstdio>

using namespace brook::bootloader::recovery_key;

static std::string Shown(const State& s, unsigned* column = nullptr) {
    char out[DisplayChars + 1];
    const unsigned c = s.Display(out);
    if (column) *column = c;
    return out;
}
static void Type(State& s, const char* text) { for (; *text; ++text) s.Key(0, uint16_t(*text)); }
static std::string Compact(const char* text) {
    std::string c;
    for (; *text; ++text) if (*text != '-') c += *text;
    return c;
}
// Type characters one by one; the index of the first refused keystroke, or
// chars.size() when Enter is the first refusal, or -1 when Enter submits.
static int FirstRefusal(const std::string& chars, int* flash = nullptr) {
    State s;
    for (unsigned i = 0; i < chars.size(); ++i)
        if (s.Key(0, uint16_t(chars[i])) == Action::Rejected) {
            if (flash) *flash = s.flash;
            return int(i);
        }
    if (s.Key(0, u'\r') == Action::Submit) return -1;
    if (flash) *flash = s.flash;
    return int(chars.size());
}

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

    // Editing at the cursor (v1: insert semantics).
    unsigned column = 0;
    assert(s.Kind() == Format::V1);
    assert(s.Key(ScanLeft, 0) == Action::Moved && s.cursor == 7);
    assert(s.Key(0, u'\b') == Action::Changed && std::string(s.text) == "07544KQ" && s.cursor == 6);
    assert(Shown(s, &column) == "0754-4KQ" && column == 7);           // hyphen counted in the column
    assert(s.Key(0, u'c') == Action::Changed && std::string(s.text) == "07544KCQ" && s.cursor == 7);
    assert(s.Key(ScanHome, 0) == Action::Moved && s.cursor == 0);
    assert(s.Key(0, u'\b') == Action::Ignored && s.Key(ScanLeft, 0) == Action::Ignored);
    assert(s.Key(ScanDelete, 0) == Action::Ignored);                    // the format character stays
    assert(s.Key(0, u'7') == Action::Rejected && s.flash == 0);       // v1 keys start with '0'
    assert(s.Key(ScanRight, 0) == Action::Moved && s.Key(ScanDelete, 0) == Action::Changed);
    assert(std::string(s.text) == "0544KCQ");
    assert(s.Key(0, u'7') == Action::Changed && std::string(s.text) == "07544KCQ" && s.cursor == 2);
    assert(s.Key(ScanEnd, 0) == Action::Moved && s.cursor == 8);
    assert(s.Key(ScanDelete, 0) == Action::Ignored && s.Key(ScanRight, 0) == Action::Ignored);
    Shown(s, &column);
    assert(column == 9);
    assert(s.Key(0, u'\r') == Action::Rejected);                       // short: Enter refused
    assert(s.Key(ScanEsc, 0) == Action::Cancel);

    // Real keys typed with or without hyphens, any case, decode: v3 (new
    // keys), v2 and v1 (older keys), and v1 re-presented as v2 and v3.
    uint8_t secret[32], decoded[32];
    for (unsigned i = 0; i < 32; ++i) secret[i] = uint8_t(i * 37 + 11);
    char text[BRKVOL_RECOVERY_TEXT], v1[BRKVOL_RECOVERY_V1_TEXT], v2[BRKVOL_RECOVERY_TEXT];
    char fromv1[BRKVOL_RECOVERY_TEXT];
    brkvol_recovery_encode(secret, text);
    brkvol_recovery_encode_v1(secret, v1);
    assert(brkvol_recovery_present_v2(v1, std::strlen(v1), v2) == BRKVOL_OK);
    assert(brkvol_recovery_present_v3(v1, std::strlen(v1), fromv1) == BRKVOL_OK && !std::strcmp(fromv1, text));
    assert(brkvol_recovery_present_v3(v2, std::strlen(v2), fromv1) == BRKVOL_OK && !std::strcmp(fromv1, text));
    assert(std::strlen(text) == V3Chars + 13 && text[0] == '3' && v1[0] == '0');
    assert(std::strlen(v2) == DisplayChars && v2[0] == '4');
    for (const char* p = text; *p; ++p) assert(*p == '-' || Normalize(uint16_t(*p)) == *p);   // encoder alphabet
    for (const char* key : {static_cast<const char*>(text), static_cast<const char*>(v2),
                            static_cast<const char*>(v1)})
        for (int form = 0; form < 3; ++form) {
            State k;
            for (const char* p = key; *p; ++p) {
                char c = *p;
                if (form == 1 && c == '-') continue;
                if (form == 2 && c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
                assert(k.Key(0, uint16_t(c)) == (c == '-' ? Action::Ignored : Action::Changed));
            }
            const Format want = key == text ? Format::V3 : key == v2 ? Format::V2 : Format::V1;
            const unsigned chars = key == text ? V3Chars : key == v2 ? V2Chars : V1Chars;
            assert(k.Kind() == want && k.length == k.Total());
            assert(k.length == chars && Shown(k) == key && !k.AnyBad());
            assert(k.Key(0, u'7') == Action::Rejected && k.length == k.Total());
            assert(k.Key(0, u'\r') == Action::Submit);
            assert(brkvol_recovery_decode(k.text, k.length, decoded) == BRKVOL_OK && !std::memcmp(decoded, secret, 32));
        }

    // v2 live checks: for every single error, the keystroke that refuses it.
    // Substitution in a check character: refused as typed. Substitution or
    // transposition inside a group: refused at the next check character (the
    // next group's first keystroke, or the trailing check). Transposition
    // across a group boundary: refused at the check character.
    static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    uint64_t seed = 0x2545f4914f6cdd1dull;
    const auto next = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
    unsigned subs = 0, trans = 0, drops = 0, dropsFirst = 0, swaps = 0, swapsLive = 0, swapsFirst = 0;
    for (int n = 0; n < 48; ++n) {
        uint8_t key[32];
        for (auto& x : key) x = uint8_t(next());
        char encoded[BRKVOL_RECOVERY_TEXT], encoded3[BRKVOL_RECOVERY_TEXT];
        brkvol_recovery_encode(key, encoded3);
        assert(brkvol_recovery_present_v2(encoded3, std::strlen(encoded3), encoded) == BRKVOL_OK);
        const std::string c = Compact(encoded);
        assert(FirstRefusal(c) == -1);
        const auto expectedFor = [](unsigned p) { return brkvol_rv2_is_check(p) ? int(p) : int(5 * (p / 5 + 1)); };
        for (unsigned p = 0; p < c.size(); ++p)
            for (int j = 0; j < 32; ++j) {
                if (alphabet[j] == c[p]) continue;
                std::string t = c;
                t[p] = alphabet[j];
                int flash = -2;
                const int at = FirstRefusal(t, &flash);
                if (p == 0 && t[0] == '0') {
                    // '0' starts a v1 key: 71 characters are refused at the 57th.
                    assert(at == int(V1Chars));
                } else if (p == 0 && t[0] == '3') {
                    assert(at != -1);   // reads as v3: refused somewhere
                } else {
                    assert(at == expectedFor(p));
                    // The red group: the one holding the typo (a wrong check
                    // character flashes the group it covers).
                    const unsigned g = p / 5;
                    assert(flash == (p == 0 ? 0 : brkvol_rv2_is_check(p) ? int(g) - 1 : int(g)));
                }
                ++subs;
            }
        for (unsigned p = 0; p + 1 < c.size(); ++p) {
            if (c[p] == c[p + 1]) continue;
            std::string t = c;
            std::swap(t[p], t[p + 1]);
            const int at = FirstRefusal(t);
            if (p == 0) assert(at == int(V1Chars));   // "04..." reads as v1
            else if (brkvol_rv2_is_check(p)) assert(at == int(p));
            else if (brkvol_rv2_is_check(p + 1)) assert(at == int(p + 1));
            else assert(at == int(5 * (p / 5 + 1)));
            ++trans;
        }
        // Dropped group g (its check character and data): the next group's
        // check lands in g's place. Refused there unless it happens to match
        // (1 in 32); then always at the following check, which differs only
        // in the position symbol. Group 0 dropped: no format lead.
        for (unsigned g = 1; g < BRKVOL_RV_GROUPS; ++g) {
            std::string t = c;
            t.erase(5 * g, 5);
            const int at = FirstRefusal(t);
            assert(at == int(5 * g) || at == int(5 * (g + 1)) || (g == 13 && at == int(t.size())));
            assert(at != -1);
            dropsFirst += at == int(5 * g);
            ++drops;
        }
        {
            std::string t = c;
            t.erase(0, 5);
            assert(FirstRefusal(t) != -1);
        }
        // Swapped groups (with their check characters): refused live at a
        // check character, or else Enter is accepted and the whole-key check
        // refuses the key (the decoder), never unlocking a wrong key.
        for (unsigned g = 0; g < BRKVOL_RV_GROUPS; ++g)
            for (unsigned h = g + 1; h < BRKVOL_RV_GROUPS; ++h) {
                std::string t = c;
                if (t.compare(5 * g, 5, t, 5 * h, 5) == 0) continue;
                for (unsigned k = 0; k < 5; ++k) std::swap(t[5 * g + k], t[5 * h + k]);
                const int at = FirstRefusal(t);
                if (at >= 0) ++swapsLive;
                else assert(brkvol_recovery_decode(t.data(), t.size(), decoded) != BRKVOL_OK);
                swapsFirst += at == int(5 * g);
                ++swaps;
            }
    }
    assert(dropsFirst * 32 >= drops * 28);   // ~31/32 at the first keystroke
    std::printf("v2 entry: %u substitutions, %u transpositions refused at the expected keystroke; "
                "dropped groups %u/%u at the first keystroke (rest at the next); swapped groups %u/%u live "
                "(%u at the first keystroke), rest by the whole-key check\n",
                subs, trans, dropsFirst, drops, swapsLive, swaps, swapsFirst);

    // v3 live checks: every single error is refused at the end of its own
    // group (the group's fifth character), and that group flashes. A dropped,
    // repeated or swapped group is refused at the end of the group it lands
    // in (only the position symbol differs).
    unsigned subs3 = 0, trans3 = 0, drops3 = 0, repeats3 = 0, swaps3 = 0;
    for (int n = 0; n < 48; ++n) {
        uint8_t key[32];
        for (auto& x : key) x = uint8_t(next());
        char encoded[BRKVOL_RECOVERY_TEXT];
        brkvol_recovery_encode(key, encoded);
        const std::string c = Compact(encoded);
        assert(c.size() == V3Chars && c[0] == '3' && FirstRefusal(c) == -1);
        const auto end = [](unsigned g) { return int(5 * g + 4); };
        for (unsigned p = 0; p < c.size(); ++p)
            for (int j = 0; j < 32; ++j) {
                if (alphabet[j] == c[p]) continue;
                std::string t = c;
                t[p] = alphabet[j];
                int flash = -2;
                const int at = FirstRefusal(t, &flash);
                if (p == 0) {
                    // Another first character is another format: '0' (v1)
                    // refuses the 57th character, '4' (v2) somewhere, the
                    // rest at once.
                    if (t[0] == '0') assert(at == int(V1Chars));
                    else if (t[0] == '4') assert(at != -1);
                    else assert(at == 0 && flash == 0);
                } else {
                    assert(at == end(p / 5) && flash == int(p / 5));
                }
                ++subs3;
            }
        for (unsigned p = 0; p + 1 < c.size(); ++p) {
            if (c[p] == c[p + 1]) continue;
            std::string t = c;
            std::swap(t[p], t[p + 1]);
            int flash = -2;
            const int at = FirstRefusal(t, &flash);
            if (p == 0) {
                if (t[0] == '0') assert(at == int(V1Chars));
                else if (t[0] == '4') assert(at != -1);
                else assert(at == 0);
            } else {
                // Inside a group, or across a boundary (the earlier group's
                // last character changed): refused at that group's end.
                assert(at == end(p / 5) && flash == int(p / 5));
            }
            ++trans3;
        }
        for (unsigned g = 0; g < BRKVOL_RV_GROUPS; ++g) {
            // Dropped group g: the next group lands in g's place.
            std::string t = c;
            t.erase(5 * g, 5);
            int flash = -2;
            const int at = FirstRefusal(t, &flash);
            if (g == 0) assert(at != -1);
            else if (g + 1 < BRKVOL_RV_GROUPS) assert(at == end(g) && flash == int(g));
            else assert(at == int(t.size()) && flash == int(g));   // last group missing: Enter refused
            ++drops3;
            // Repeated group g: the copy lands in g + 1's place.
            if (g + 1 < BRKVOL_RV_GROUPS) {
                std::string r = c;
                r.insert(5 * (g + 1), c, 5 * g, 5);
                assert(FirstRefusal(r, &flash) == end(g + 1) && flash == int(g + 1));
                ++repeats3;
            }
        }
        for (unsigned g = 1; g < BRKVOL_RV_GROUPS; ++g)
            for (unsigned h = g + 1; h < BRKVOL_RV_GROUPS; ++h) {
                std::string t = c;
                for (unsigned k = 0; k < 5; ++k) std::swap(t[5 * g + k], t[5 * h + k]);
                assert(FirstRefusal(t) == end(g));
                ++swaps3;
            }
    }
    std::printf("v3 entry: %u substitutions, %u transpositions, %u dropped, %u repeated and %u swapped "
                "groups, all refused at the end of their group\n",
                subs3, trans3, drops3, repeats3, swaps3);

    // v3 editing: overwrite in place; inside a complete group an edit that
    // breaks it is refused and flashes that group; inside an incomplete
    // group edits are free and the group is checked when it is completed.
    {
        State k;
        Type(k, text);
        const std::string good = k.text;
        assert(k.Kind() == Format::V3 && k.Total() == V3Chars && k.Groups() == 14);
        k.cursor = 6;   // group 1, first data character
        const char other = good[6] == 'A' ? 'B' : 'A';
        assert(k.Key(0, uint16_t(other)) == Action::Rejected && k.flash == 1 && k.text == good && k.shake);
        assert(k.Key(0, uint16_t(good[6])) == Action::Changed && k.cursor == 7 && k.flash == -1);
        k.cursor = 5;   // group 1's check
        const char wrong = good[5] == 'A' ? 'B' : 'A';
        assert(k.Key(0, uint16_t(wrong)) == Action::Rejected && k.flash == 1 && k.text == good);
        k.cursor = 1;   // group 0's check (after the format character)
        assert(k.Key(0, uint16_t(good[1] == 'A' ? 'B' : 'A')) == Action::Rejected && k.flash == 0);
        k.cursor = 0;   // the format character is fixed
        assert(k.Key(0, u'4') == Action::Rejected && k.flash == 0 && k.text == good);
        assert(k.Key(0, u'3') == Action::Changed && k.cursor == 1);
        k.cursor = 10;
        assert(k.Key(0, u'\b') == Action::Moved && k.cursor == 9);
        assert(k.Key(ScanDelete, 0) == Action::Ignored);
        assert(k.Key(ScanEnd, 0) == Action::Moved && k.Key(0, u'\b') == Action::Changed && k.length == V3Chars - 1);
        assert(k.Key(0, u'\r') == Action::Rejected && k.flash == 13);   // last group incomplete
        char line[State::LineMax + 1];
        unsigned caret = 0;
        k.TextLine(200, false, line, caret);
        assert(std::string(line).find("[69/70] group 14?") != std::string::npos);
        assert(k.Key(0, uint16_t(good[69])) == Action::Changed && k.Key(0, u'\r') == Action::Submit);

        // An incomplete group: a wrong data character is accepted until the
        // group's last character, which is refused; fixing it lets it in.
        State m;
        for (unsigned i = 0; i < 18; ++i) m.Key(0, uint16_t(good[i]));   // group 3: check + 2 data
        const char bad = good[16] == 'A' ? 'B' : 'A';
        m.cursor = 16;
        assert(m.Key(0, uint16_t(bad)) == Action::Changed && !m.AnyBad());
        assert(m.Key(ScanEnd, 0) == Action::Moved && m.Key(0, uint16_t(good[18])) == Action::Changed);
        assert(m.Key(0, uint16_t(good[19])) == Action::Rejected && m.flash == 3 && m.length == 19);
        m.cursor = 16;
        assert(m.Key(0, uint16_t(good[16])) == Action::Changed);
        assert(m.Key(ScanEnd, 0) == Action::Moved && m.Key(0, uint16_t(good[19])) == Action::Changed);
        assert(m.length == 20 && !m.AnyBad());

        // Only a format lead or v1's '0' may start a key.
        State e;
        assert(e.Key(0, u'7') == Action::Rejected && e.flash == 0 && e.length == 0);
        assert(e.Key(0, u'3') == Action::Changed && e.Kind() == Format::V3 && e.Total() == V3Chars);
        assert(e.Key(0, u'\b') == Action::Changed && e.length == 0 && e.Kind() == Format::Unknown);
        assert(e.Total() == V3Chars);   // an empty key is shown as v3
    }

    // v2 editing: overwrite in place; a data edit that contradicts an
    // existing check is refused and flashes its group; Backspace in the
    // middle moves left, at the end deletes; Delete only at the last.
    {
        State k;
        Type(k, v2);
        const std::string good = k.text;
        assert(k.Key(ScanHome, 0) == Action::Moved);
        assert(k.Key(ScanRight, 0) == Action::Moved && k.cursor == 1);
        const char other = good[1] == 'A' ? 'B' : 'A';
        assert(k.Key(0, uint16_t(other)) == Action::Rejected && k.flash == 0 && k.text == good && k.shake);
        assert(k.Key(0, uint16_t(good[1])) == Action::Changed && k.cursor == 2 && k.flash == -1);
        k.cursor = 10;   // the lead of group 2
        const char wrong = good[10] == 'A' ? 'B' : 'A';
        assert(k.Key(0, uint16_t(wrong)) == Action::Rejected && k.flash == 1 && k.text == good);
        assert(k.Key(0, u'\b') == Action::Moved && k.cursor == 9);
        assert(k.Key(ScanDelete, 0) == Action::Ignored);
        assert(k.Key(ScanEnd, 0) == Action::Moved && k.Key(0, u'\b') == Action::Changed && k.length == V2Chars - 1);
        assert(k.Key(0, u'\r') == Action::Rejected && k.flash == 14);   // trailing check missing
        k.cursor = k.length - 1;
        assert(k.Key(ScanDelete, 0) == Action::Changed && k.length == V2Chars - 2);
        // The count line names the refused group (1-based).
        char line[State::LineMax + 1];
        unsigned caret = 0;
        k.Key(0, u'\r');
        k.TextLine(200, false, line, caret);
        assert(std::string(line).find("[69/71] group 14?") != std::string::npos);
        // Only the format lead or v1's '0' may start a key.
        State e;
        assert(e.Key(0, u'7') == Action::Rejected && e.flash == 0 && e.length == 0);
        assert(e.Key(0, u'4') == Action::Changed && e.Kind() == Format::V2 && e.Total() == V2Chars);
        assert(e.Key(0, u'\b') == Action::Changed && e.length == 0 && e.Kind() == Format::Unknown);
    }

    // Three-line layout. Groups go to lines in about equal counts (sizes
    // differ by at most one, earlier lines larger) for any group count.
    for (unsigned groups = 1; groups <= 30; ++groups) {
        unsigned count[3]{};
        unsigned last = 0;
        for (unsigned g = 0; g < groups; ++g) {
            const unsigned l = brkvol_rv_line(g, groups);
            assert(l < 3 && l >= last);
            last = l;
            ++count[l];
        }
        assert(count[0] + count[1] + count[2] == groups);
        assert(count[0] >= count[1] && count[1] >= count[2] && count[0] - count[2] <= 1);
        assert(brkvol_rv_line(groups, groups) == 2);   // v2's trailing check: last line
    }
    {
        // 14 groups: 5 + 5 + 4 on all formats; v2's trailing check ends line 3.
        State k3, k2, k1;
        Type(k3, text);
        Type(k2, v2);
        Type(k1, v1);
        for (unsigned g = 0; g < 15; ++g) {
            const unsigned want = g < 5 ? 0 : g < 10 ? 1 : 2;
            assert(k2.Place(5 * g).line == want && k2.Place(5 * g).column == (g % 5) * 6);
            if (g < 14) assert(k1.Place(4 * g).line == want && k1.Place(4 * g).column == (g % 5) * 5);
            if (g < 14) assert(k3.Place(5 * g).line == want && k3.Place(5 * g).column == (g % 5) * 6);
        }
        char row[LineChars + 1];
        const std::string all = v2, all3 = text;
        assert(k2.LineText(0, row) == 29 && all.substr(0, 29) == row);
        assert(k2.LineText(1, row) == 29 && all.substr(30, 29) == row);
        assert(k2.LineText(2, row) == 25 && all.substr(60) == row);
        assert(k3.LineText(0, row) == 29 && all3.substr(0, 29) == row);
        assert(k3.LineText(1, row) == 29 && all3.substr(30, 29) == row);
        assert(k3.LineText(2, row) == 23 && all3.substr(60) == row);
        assert(k1.LineText(2, row) == 19 && std::string(v1).substr(50) == row);
        // Typing flows across lines; Backspace crosses back.
        State t;
        for (unsigned i = 0; i < 25; ++i) t.Key(0, uint16_t(Compact(text)[i]));
        assert(t.Place(t.cursor).line == 1 && t.Place(t.cursor).column == 0);
        assert(t.Key(0, u'\b') == Action::Changed && t.Place(t.cursor).line == 0 && t.Place(t.cursor).column == 28);
        assert(t.Key(ScanRight, 0) == Action::Ignored);
        t.Key(0, uint16_t(Compact(text)[24]));
        assert(t.Key(ScanLeft, 0) == Action::Moved && t.Place(t.cursor).line == 0);
        assert(t.Key(ScanRight, 0) == Action::Moved && t.Place(t.cursor).line == 1);
        // Text rows fit 80 columns at every length, for both formats; the
        // caret sits on the line of the cursor.
        for (const char* key : {static_cast<const char*>(text), static_cast<const char*>(v2),
                                static_cast<const char*>(v1)}) {
            const std::string chars = Compact(key);
            State r;
            char rows[Lines][State::LineMax + 1];
            for (unsigned typed = 0; typed <= chars.size(); ++typed) {
                unsigned crow = 9, ccol = 0;
                assert(r.TextRows(80, rows, crow, ccol));
                for (unsigned l = 0; l < Lines; ++l) assert(std::strlen(rows[l]) == 79);
                assert(crow == r.Place(r.cursor).line && ccol == State::RowIndent + r.Place(r.cursor).column);
                assert(ccol < 79);
                const std::string first = rows[0];
                assert(first.rfind("Recovery key: ", 0) == 0);
                const std::string count = "[" + std::to_string(typed) + "/" + std::to_string(r.Total()) + "]";
                assert(first.find(count) != std::string::npos);
                if (typed < chars.size()) r.Key(0, uint16_t(chars[typed]));
            }
            std::string joined;
            for (unsigned l = 0; l < Lines; ++l) {
                std::string t = rows[l];
                t = t.substr(State::RowIndent, LineChars);
                while (!t.empty() && t.back() == ' ') t.pop_back();
                joined += (l ? "-" : "") + t;
            }
            assert(joined == key);
        }
        char rows[Lines][State::LineMax + 1];
        unsigned crow = 0, ccol = 0;
        State narrow;
        assert(!narrow.TextRows(50, rows, crow, ccol));   // too narrow: the one-line echo is used
    }
    // Glyphs exist for every display character.
    for (const char* p = "0123456789ABCDEFGHJKMNPQRSTVWXYZ-"; *p; ++p) assert(Glyph(*p));
    assert(!Glyph('I') && !Glyph('L') && !Glyph('O') && !Glyph('U'));
    // T2f: the one-line text echo never reaches the console width, so a CR
    // redraw stays on one line; the caret column points at the cursor.
    {
        State k;
        char line[State::LineMax + 1];
        unsigned caret = 0;
        for (const unsigned columns : {20u, 40u, 80u, 100u, 128u, 200u})
            for (const bool large : {false, true})
                for (const char* key : {static_cast<const char*>(text), static_cast<const char*>(v2),
                                        static_cast<const char*>(v1)}) {
                    State e;
                    const std::string chars = Compact(key);
                    for (unsigned typed = 0; typed <= chars.size(); ++typed) {
                        const unsigned n = e.TextLine(columns, large, line, caret);
                        const unsigned width = (columns > State::LineMax ? State::LineMax + 1 : columns) - 1;
                        assert(n == width && std::strlen(line) == n && caret < width);
                        const std::string t(line);
                        const std::string count = "[" + std::to_string(typed) + "/" + std::to_string(e.Total()) + "]";
                        assert(t.find(count) != std::string::npos);
                        if (typed < chars.size()) e.Key(0, uint16_t(chars[typed]));
                    }
                }
        Type(k, "0754");
        // 100 columns: the whole key plus the count fits.
        k.TextLine(100, false, line, caret);
        assert(std::string(line).rfind("Recovery key: 0754  [4/56]", 0) == 0 && caret == 14 + 4);
        for (unsigned i = 4; i < V1Chars; ++i) k.Key(0, u'B');
        // 80 columns with the large rendering: count only.
        k.TextLine(80, true, line, caret);
        assert(std::string(line).rfind("Recovery key (see large text):  [56/56]", 0) == 0);
        // 80 columns without it: a window that follows the cursor.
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
