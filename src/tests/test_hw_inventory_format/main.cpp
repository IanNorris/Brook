// The hardware inventory text writer and the formatters' results, through the Rust facade (task #61).
//
// Removes-Test replacements: the PCI header, BAR, bridge window, conventional and extended capability and
// resizable BAR tests of this file, which called the C++ formatter internals the cutover deleted, are covered by
// parity_hw_inventory_pci, parity_hw_inventory_pci_resume and their goldens, and by the Rust unit tests of
// rust/kernel/src/diagnostics/hardware_inventory/.
//
// A refused call (Rust refusing a buffer it cannot write, such as a null buffer with a capacity) leaves the text
// unchanged and sets the sticky overflow flag (ruling N1758). The formatters report it as false, which
// hw_inventory.cpp turns into its "unavailable" line.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "hw_inventory_format.h"

using namespace brook;

namespace {

void Require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        std::exit(1);
    }
}

// A refused append sets overflow() and leaves the text as it was (the mutant: an Append that ignores refusal).
void TestRefusedAppendSetsOverflow() {
    HwText text(nullptr, 8, HwText::BufferIsZeroed{});
    text.ch('x');
    Require(text.overflow(), "a refused ch sets overflow");
    Require(text.length() == 0, "a refused ch leaves the length unchanged");
    text.dec(42);
    text.str("abc");
    text.end();
    Require(text.length() == 0, "refused writes leave the text unchanged");
}

// A null string appends nothing and is not a refusal, as the original's `s &&` check did.
void TestNullStringIsNoOp() {
    char buffer[8];
    HwText text(buffer, sizeof buffer);
    text.str(nullptr);
    Require(text.length() == 0 && !text.overflow(), "a null string on a writable buffer is a no-op");
    HwText unbacked(nullptr, 8, HwText::BufferIsZeroed{});
    unbacked.str(nullptr);
    Require(!unbacked.overflow(), "a null string on a refusing writer is still a no-op");
}

// A refused start (the constructor's terminating write) sets the flag too.
void TestRefusedStartSetsOverflow() {
    HwText text(nullptr, 8);
    Require(text.overflow(), "a refused start sets overflow");
}

// A writable text formats as before the cutover.
void TestWritesText() {
    char buffer[64];
    HwText text(buffer, sizeof buffer);
    text.str("a");
    text.ch(' ');
    text.dec(7);
    text.ch(' ');
    text.hx(255, 2);
    text.end();
    Require(std::strcmp(text.data(), "a 7 0xff\n") == 0 && !text.overflow(), "the writer formats text");
}

// Every member the inventory calls reaches its own facade function with its own arguments, and each one alone
// reports a refusal (a fresh writer per call, since the flag is sticky).
void TestEveryMemberForwards() {
    char buffer[96];
    HwText text(buffer, sizeof buffer);
    text.raw("a\x01z!", 3);
    text.ch(' ');
    text.hex(0x2a, 4);
    text.ch(' ');
    text.hex(0x2a);
    text.ch(' ');
    text.hx(0x2a, 4);
    text.ch(' ');
    text.size(16384);
    text.ch(' ');
    text.size(1000);
    Require(std::strcmp(text.data(), "a.z 002a 2a 0x002a 16KB 1000B") == 0, "each member formats its own way");
    const auto refuses = [](auto append, const char* what) {
        HwText refused(nullptr, 8, HwText::BufferIsZeroed{});
        append(refused);
        Require(refused.overflow() && refused.length() == 0, what);
    };
    refuses([](HwText& t) { t.ch('x'); }, "ch reports a refusal");
    refuses([](HwText& t) { t.str("x"); }, "str reports a refusal");
    refuses([](HwText& t) { t.raw("x", 1); }, "raw reports a refusal");
    refuses([](HwText& t) { t.hex(1); }, "hex reports a refusal");
    refuses([](HwText& t) { t.hx(1); }, "hx reports a refusal");
    refuses([](HwText& t) { t.dec(1); }, "dec reports a refusal");
    refuses([](HwText& t) { t.size(1); }, "size reports a refusal");
    refuses([](HwText& t) { t.end(); }, "end reports a refusal");
}

// Both formatters return false for a refused text and leave it unchanged, and true when they write. The two
// "unavailable" lines hw_inventory.cpp writes on false are checked by reading only: that file is kernel code the
// host tests cannot reach, and [[nodiscard]] on the formatters makes the caller look at the result.
void TestFormattersReportRefusal() {
    const uint8_t table[48] = {};
    HwText refused(nullptr, 8, HwText::BufferIsZeroed{});
    Require(!HwFormatDmar(refused, table, sizeof table), "a refused DMAR format returns false");
    Require(refused.length() == 0, "a refused DMAR format leaves the text unchanged");
    HwText refusedFunction(nullptr, 8, HwText::BufferIsZeroed{});
    const bool written = HwFormatPciFunction(refusedFunction, 0, 0, 0, [](uint16_t) { return 0u; }, false);
    Require(!written, "a refused PCI format returns false");
    Require(refusedFunction.length() == 0, "a refused PCI format leaves the text unchanged");

    char buffer[256];
    HwText text(buffer, sizeof buffer);
    Require(HwFormatDmar(text, table, sizeof table), "a DMAR format into a writable text returns true");
}

}  // namespace

int main() {
    TestRefusedAppendSetsOverflow();
    TestNullStringIsNoOp();
    TestRefusedStartSetsOverflow();
    TestWritesText();
    TestEveryMemberForwards();
    TestFormattersReportRefusal();
    std::puts("test_hw_inventory_format: ok");
    return 0;
}
