#pragma once
// C++ facade for the debug channel's inject argument parsing, implemented in Rust
// (rust/kernel/src/input/injection/InjectParse.rs, exports in exports/InjectParseExports.rs).
// Until the cutover the C++ original in inject_parse.h stays, so the facade lives in
// brook::rust_facade; the cutover deletes the original bodies and adds using-declarations for
// these three functions to namespace brook.
//
// Contract (each export's # Safety): the string is NUL-terminated or at least
// BrookRustInjectParseMaximumTextBytes + 1 bytes long, readable, and nobody writes it during the
// call; the caller owns it and is blocked here. LendNulTerminatedText measures it with that bound
// and lends the bytes without the NUL. Out-parameters are written only when the parse succeeds
// (the original wrote dx, and the button, before it knew); text longer than the bound is refused,
// which no real command reaches (the bound is a whole command line).
#include <stdint.h>

#include "brook_rust.h"
#include "ForeignText.h"

namespace brook::rust_facade {

// An optionally signed decimal at `text`; returns the bytes it took (0 = none) and writes `value`
// only then.
inline int InjectParseInt(const char* text, int32_t* value) {
    const BrookRustInjectParsedNumber parsed = brook_rust_input_inject_parse_number(
        LendNulTerminatedText(text, BrookRustInjectParseMaximumTextBytes));
    if (!parsed.succeeded) return 0;
    *value = parsed.value;
    // consumed is at most the bound, so it fits an int.
    return static_cast<int>(parsed.consumed);
}

// "<dx> <dy>" with |d| <= 4096 and nothing after; writes both deltas only on success.
inline bool InjectParseRel(const char* text, int32_t* deltaX, int32_t* deltaY) {
    const BrookRustInjectParsedMotion parsed = brook_rust_input_inject_parse_relative_motion(
        LendNulTerminatedText(text, BrookRustInjectParseMaximumTextBytes));
    if (!parsed.succeeded) return false;
    *deltaX = parsed.delta_x;
    *deltaY = parsed.delta_y;
    return true;
}

// "<0|1|2> down|up" -> button index and direction; writes both only on success.
inline bool InjectParseButton(const char* text, uint8_t* button, bool* down) {
    const BrookRustInjectParsedButton parsed = brook_rust_input_inject_parse_button(
        LendNulTerminatedText(text, BrookRustInjectParseMaximumTextBytes));
    if (!parsed.succeeded) return false;
    *button = parsed.button;
    *down = parsed.pressed;
    return true;
}

}  // namespace brook::rust_facade
