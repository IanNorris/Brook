// C++ shims that Brook's Rust code calls (docs/brook/unsafe-policy.md section 2).
//
// Every function here is extern "C", takes no variadics and no C++ types, and
// is named brook_runtime_<verb>. Rust never calls a variadic C++ function
// itself: these shims do, with a fixed "%s" format. The kernel formatters have
// no "%.*s", so each shim copies (pointer, length) text into a bounded,
// NUL-terminated scratch buffer first. Each Rust import names exactly one of
// these definitions on its FACADE line, so changing one re-opens that unsafe
// entry's review.

#include <stddef.h>
#include <stdint.h>

// brook_runtime_log has no C++ header of its own: the generated header declares it from
// the Rust import, so the definition below is compiled against that signature.
#include "brook_rust.h"

#include "kprintf.h"
#include "panic.h"

namespace {

// One kernel log write. Rust's KernelLog flushes at most KernelLogLineBytes
// (256) per call; longer text is split here too, so any length is safe.
constexpr size_t RustLogChunkBytes = 256;
// Panic message and file name limits. Rust formats its message into
// PanicMessageBytes (512), so nothing is lost there; the file name is a
// source path and rarely approaches the limit. Longer text is truncated.
constexpr size_t RustPanicMessageBytes = 512;
constexpr size_t RustPanicFileBytes = 256;

// Copies up to destinationBytes - 1 bytes of (text, length) and NUL-terminates.
// Embedded NULs end the text early in the formatter; that only shortens output.
void CopyBounded(char* destination, size_t destinationBytes, const uint8_t* text, size_t length)
{
    size_t copied = length < destinationBytes - 1 ? length : destinationBytes - 1;
    if (text == nullptr) copied = 0;
    for (size_t index = 0; index < copied; index++)
        destination[index] = static_cast<char>(text[index]);
    destination[copied] = '\0';
}

} // namespace

// The shims are declared inside one extern "C" block, so each definition
// reads as a plain function (which the unsafe registry's FACADE lines name).
extern "C" {

// Writes length bytes at text to the kernel log (serial and, once ready, the
// TTY) through KPrintf. Reads the bytes during the call only and keeps no
// pointer. Not for interrupt context: KPrintf is not re-entrant.
void brook_runtime_log(const uint8_t* text, size_t length)
{
    char chunk[RustLogChunkBytes + 1];
    size_t offset = 0;
    while (offset < length)
    {
        size_t part = length - offset < RustLogChunkBytes ? length - offset : RustLogChunkBytes;
        CopyBounded(chunk, sizeof(chunk), text + offset, part);
        brook::KPrintf("%s", chunk);
        offset += part;
    }
}

// Rust's #[panic_handler] lands here: reports "rust panic: <message> at
// <file>:<line>" through KernelPanic and never returns. Reads both texts
// during the call only.
[[noreturn]] void brook_runtime_panic(const uint8_t* message, size_t messageLength,
                                    const uint8_t* file, size_t fileLength, uint32_t line)
{
    char messageText[RustPanicMessageBytes + 1];
    char fileText[RustPanicFileBytes + 1];
    CopyBounded(messageText, sizeof(messageText), message, messageLength);
    CopyBounded(fileText, sizeof(fileText), file, fileLength);
    KernelPanic("rust panic: %s at %s:%u\n", messageText, fileText, line);
}

} // extern "C"
