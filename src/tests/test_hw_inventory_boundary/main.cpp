// The hardware inventory exports' refusals and uninitialized output (#52), called directly through the
// generated header and through the facade: a null buffer with a length, a writer state that does not fit
// its buffer, an input that overlaps the text buffer and an MCFG output that is not whole entries are all
// refused, a refused call leaves every byte of the lent buffer untouched and the HwText unchanged, and the
// facade reports the refusal. The C++ original never fails, so parity_hw_inventory_tables has no failing
// case and cannot see this; valid calls are covered there.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "brook_rust.h"
#include "hw_inventory_format.h"
#include "rust_facade/HwInventoryFormat.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "CHECK failed %s:%d %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

namespace {

constexpr uint8_t Sentinel = 0xa5;
constexpr size_t TextBytes = 64;
constexpr size_t GuardBytes = 16;
constexpr uint32_t SentinelLength = 7;

BrookRustForeignBytesMut Out(uint8_t* pointer, size_t length) { return BrookRustForeignBytesMut{pointer, length}; }
BrookRustForeignBytes In(const void* pointer, size_t length) {
    return BrookRustForeignBytes{static_cast<const uint8_t*>(pointer), length};
}

// A text buffer of TextBytes plus guards, all at a sentinel; the writer state a caller could keep.
struct Fixture {
    std::vector<uint8_t> buffer = std::vector<uint8_t>(TextBytes + GuardBytes, Sentinel);
    BrookRustHwTextStateIn state{SentinelLength, 1};
    void ExpectUntouched(const BrookRustHwTextOutcome& outcome, const char* what) const {
        if (outcome.succeeded) std::fprintf(stderr, "not refused: %s\n", what);
        CHECK(!outcome.succeeded);
        // A refusal hands the caller's state back unchanged.
        CHECK(outcome.length == state.length && outcome.overflow == (state.overflow != 0));
        for (uint8_t byte : buffer) CHECK(byte == Sentinel);
    }
};

}  // namespace

int main() {
    // ---- export refusals, state and buffer untouched ----
    {
        Fixture f;
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_char(Out(nullptr, TextBytes), f.state, 'x'), "char, null buffer");
    }
    for (uint32_t length : {uint32_t(TextBytes), uint32_t(TextBytes + 1), UINT32_MAX}) {
        Fixture f;
        f.state.length = length;
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_char(Out(f.buffer.data(), TextBytes), f.state, 'x'),
                          "char, length outside the buffer");
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_hex(Out(f.buffer.data(), TextBytes), f.state, 255, 4, 1),
                          "hex, length outside the buffer");
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_decimal(Out(f.buffer.data(), TextBytes), f.state, 9, 0),
                          "dec, length outside the buffer");
    }
    {
        // An empty buffer holds no text at all: any length is outside it.
        Fixture f;
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_char(Out(f.buffer.data(), 0), f.state, 'x'),
                          "char, empty buffer with a length");
    }
    {
        Fixture f;
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_string(Out(f.buffer.data(), TextBytes), f.state, In(nullptr, 5), 0),
                          "string, null text with a length");
        // The text lies inside the output, or overlaps its first or last byte.
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_string(Out(f.buffer.data(), TextBytes), f.state,
                                                                           In(f.buffer.data() + 8, 4), 0), "string, text inside output");
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_string(Out(f.buffer.data() + 8, TextBytes), f.state,
                                                                           In(f.buffer.data(), 9), 1), "raw, text overlapping the start");
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_text_string(Out(f.buffer.data(), TextBytes), f.state,
                                                                           In(f.buffer.data() + TextBytes - 1, 2), 0),
                          "string, text overlapping the end");
    }
    {
        Fixture f;
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_format_dmar(Out(f.buffer.data(), TextBytes), f.state, In(nullptr, 48)),
                          "dmar, null table with a length");
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_format_dmar(Out(f.buffer.data(), TextBytes), f.state,
                                                                           In(f.buffer.data() + 4, 48)), "dmar, table inside output");
        f.ExpectUntouched(brook_rust_diagnostics_hw_inventory_format_dmar(Out(nullptr, TextBytes), f.state, In(f.buffer.data(), 48)),
                          "dmar, null output");
    }
    // MCFG: an output that is not whole entries, a null one with a length and an overlapping table.
    for (size_t length : {size_t{1}, size_t{15}, size_t{17}, size_t{33}}) {
        std::vector<uint8_t> buffer(length + GuardBytes, Sentinel);
        const std::vector<uint8_t> table(60, 0);
        const BrookRustHwMcfgOutcome outcome =
            brook_rust_diagnostics_hw_inventory_parse_mcfg(Out(buffer.data(), length), In(table.data(), table.size()));
        CHECK(!outcome.succeeded && outcome.count == 0);
        for (uint8_t byte : buffer) CHECK(byte == Sentinel);
    }
    {
        std::vector<uint8_t> buffer(64 + GuardBytes, Sentinel);
        const std::vector<uint8_t> table(60, 0);
        CHECK(!brook_rust_diagnostics_hw_inventory_parse_mcfg(Out(nullptr, 32), In(table.data(), table.size())).succeeded);
        CHECK(!brook_rust_diagnostics_hw_inventory_parse_mcfg(Out(buffer.data(), 32), In(buffer.data() + 16, 60)).succeeded);
        for (uint8_t byte : buffer) CHECK(byte == Sentinel);
    }

    // ---- the facade reports each refusal it can still produce, and leaves the HwText unchanged ----
    {
        using namespace brook::rust_facade;
        // A writer over a null buffer with a capacity: the BufferIsZeroed constructor does not write it.
        brook::HwText nowhere(nullptr, 8, brook::HwText::BufferIsZeroed{});
        CHECK(!HwTextBegin(nowhere));
        CHECK(!HwTextCh(nowhere, 'a'));
        CHECK(!HwTextEnd(nowhere));
        CHECK(!HwTextStr(nowhere, "text"));
        CHECK(!HwTextRaw(nowhere, "text", 4));
        CHECK(!HwTextHex(nowhere, 1));
        CHECK(!HwTextHx(nowhere, 1));
        CHECK(!HwTextDec(nowhere, 1));
        CHECK(!HwTextSize(nowhere, 1024));
        const uint8_t table[48] = {};
        CHECK(!brook::rust_facade::HwFormatDmar(nowhere, table, sizeof table));
        CHECK(nowhere.length() == 0 && !nowhere.overflow());

        // Input that overlaps the writer's own buffer is refused, and the buffer is not written.
        std::vector<char> buffer(TextBytes + GuardBytes, char(Sentinel));
        brook::HwText text(buffer.data(), TextBytes, brook::HwText::BufferIsZeroed{});
        CHECK(!HwTextStr(text, buffer.data() + 8));   // reads the sentinel run as the string: inside the output
        CHECK(!HwTextRaw(text, buffer.data() + 8, 4));
        CHECK(!brook::rust_facade::HwFormatDmar(text, reinterpret_cast<const uint8_t*>(buffer.data()), 48));
        for (char byte : buffer) CHECK(uint8_t(byte) == Sentinel);
        CHECK(text.length() == 0 && !text.overflow());

        // The MCFG facade returns 0 for a null output with a capacity, and for an overlapping table.
        const uint8_t header[44] = {};
        CHECK(brook::rust_facade::HwParseMcfg(header, sizeof header, nullptr, 2) == 0);
    }

    // ---- uninitialized output: heap buffers never written are started and filled by Rust ----
    {
        using namespace brook::rust_facade;
        std::unique_ptr<char[]> raw(new char[32]);
        brook::HwText text(raw.get(), 32, brook::HwText::BufferIsZeroed{});
        CHECK(HwTextBegin(text));
        CHECK(HwTextStr(text, "pci ") && HwTextHex(text, 0x2a, 2) && HwTextEnd(text));
        CHECK(std::strcmp(raw.get(), "pci 2a\n") == 0 && text.length() == 7);
        std::unique_ptr<brook::HwMcfgEntry[]> entries(new brook::HwMcfgEntry[2]);
        uint8_t table[44 + 16] = {};
        table[44 + 10] = 1;
        table[44 + 11] = 9;
        CHECK(brook::rust_facade::HwParseMcfg(table, sizeof table, entries.get(), 2) == 1);
        CHECK(entries[0].startBus == 1 && entries[0].endBus == 9 && entries[0].base == 0);
    }

    std::puts("test_hw_inventory_boundary: ok");
    return 0;
}
