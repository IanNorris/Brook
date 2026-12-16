#pragma once
// Lending NUL-terminated C strings to Rust (rust/README.md step 1b, "NUL-terminated strings";
// first used by InjectParse.h, task #103). Rust never scans for a NUL: the facade measures the
// string here, with a bound, and lends exactly the bytes before the NUL as BrookRustForeignBytes.
// Not strnlen: the kernel's freestanding string.h shim has none, and this way the kernel and the
// host tests run the same code.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"

namespace brook::rust_facade {

// Lends `text` without its NUL. Reads text[0], text[1], ... and stops at the first NUL or after
// maximumTextBytes + 1 bytes, whichever comes first, so it never reads past a string's NUL and
// never more than maximumTextBytes + 1 bytes of a string with no NUL that early. Every byte lent
// was read and is not NUL. A string longer than maximumTextBytes is lent as exactly
// maximumTextBytes + 1 bytes, which the Rust side refuses as too long. Null is lent as null with
// length 0 (the C++ originals indexed it instead).
inline BrookRustForeignBytes LendNulTerminatedText(const char* text, size_t maximumTextBytes) {
    if (text == nullptr) return BrookRustForeignBytes{nullptr, 0};
    size_t length = 0;
    while (length <= maximumTextBytes && text[length] != '\0') length++;
    return BrookRustForeignBytes{reinterpret_cast<const uint8_t*>(text), length};
}

// Lends `text` without its NUL, truncated at maximumTextBytes, for originals that read at most
// that many bytes and used what they read instead of refusing (LastLogEncode's boot id, task
// #104). Reads text[0], text[1], ... and stops at the first NUL or after maximumTextBytes bytes,
// whichever comes first: exactly the bytes such an original read, never one more. Every byte
// lent was read and is not NUL. Null is lent as null with length 0.
inline BrookRustForeignBytes LendNulTerminatedTextTruncated(const char* text, size_t maximumTextBytes) {
    if (text == nullptr) return BrookRustForeignBytes{nullptr, 0};
    size_t length = 0;
    while (length < maximumTextBytes && text[length] != '\0') length++;
    return BrookRustForeignBytes{reinterpret_cast<const uint8_t*>(text), length};
}

}  // namespace brook::rust_facade
