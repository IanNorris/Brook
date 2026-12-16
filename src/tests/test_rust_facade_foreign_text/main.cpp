// LendNulTerminatedText (src/kernel/src/rust_facade/ForeignText.h): the bounded measurement every
// C-string facade uses. Strings without a NUL are placed at the end of a readable page followed by
// an inaccessible one, so reading even one byte too many faults.
#include <sys/mman.h>
#include <unistd.h>

#include <cassert>
#include <cstring>

#include "rust_facade/ForeignText.h"

using brook::rust_facade::LendNulTerminatedText;

namespace {

// Copies `length` bytes of `bytes` so that the last is the last readable byte of a page.
const char* PlaceAtPageEnd(const char* bytes, size_t length) {
    static char* mapping = nullptr;
    static size_t pageBytes = 0;
    if (mapping == nullptr) {
        pageBytes = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        void* pages = mmap(nullptr, 2 * pageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(pages != MAP_FAILED);
        mapping = static_cast<char*>(pages);
        const int protectedPage = mprotect(mapping + pageBytes, pageBytes, PROT_NONE);
        assert(protectedPage == 0);
        (void)protectedPage;
    }
    char* start = mapping + pageBytes - length;
    std::memcpy(start, bytes, length);
    return start;
}

void LendsNullAsAbsent() {
    const BrookRustForeignBytes lent = LendNulTerminatedText(nullptr, 8);
    assert(lent.pointer == nullptr && lent.length == 0);
}

void LendsTheBytesBeforeTheNul() {
    const char* text = "abc";
    BrookRustForeignBytes lent = LendNulTerminatedText(text, 8);
    assert(lent.pointer == reinterpret_cast<const uint8_t*>(text) && lent.length == 3);
    lent = LendNulTerminatedText("", 8);
    assert(lent.pointer != nullptr && lent.length == 0);
    lent = LendNulTerminatedText("ab\0cd", 8);
    assert(lent.length == 2);
    // Exactly at the bound is within it.
    assert(LendNulTerminatedText("abc", 3).length == 3);
}

// A string longer than the bound is lent as bound + 1 bytes, and no byte after those is read.
void StopsOneBytePastTheBound() {
    const char* unterminated = PlaceAtPageEnd("abcdef", 6);
    assert(LendNulTerminatedText(unterminated, 5).length == 6);
    assert(LendNulTerminatedText(unterminated, 2).length == 3);
    assert(LendNulTerminatedText(unterminated, 0).length == 1);
    const char* terminated = PlaceAtPageEnd("abc", 4);
    assert(LendNulTerminatedText(terminated, 100).length == 3);
}

}  // namespace

int main() {
    LendsNullAsAbsent();
    LendsTheBytesBeforeTheNul();
    StopsOneBytePastTheBound();
    return 0;
}
