// The panic journal field writers' and readers' refusals and uninitialized output (#119), called
// directly through the generated header and through the facade: a buffer of the wrong width or a null
// pointer with a length is refused, a refused call leaves every byte of the lent buffer untouched, and
// the facade reports the refusals it can still produce (a null buffer; its widths are fixed). The C++
// original never fails, so parity_panic_journal_pure has no failing case and cannot see this.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "brook_rust.h"
#include "panic_journal.h"
#include "rust_facade/PanicJournalFormat.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "CHECK failed %s:%d %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

namespace {

constexpr uint8_t Sentinel = 0xa5;
constexpr size_t GuardBytes = 16;
constexpr uint32_t Value32 = 0x01020304u;
constexpr uint64_t Value64 = 0x0102030405060708ull;

BrookRustForeignBytesMut LendMutable(uint8_t* pointer, size_t length) { return BrookRustForeignBytesMut{pointer, length}; }
BrookRustForeignBytes Lend(const uint8_t* pointer, size_t length) { return BrookRustForeignBytes{pointer, length}; }

// Runs `call` on a sentinel-filled buffer lent with `length` bytes (plus guards after it) and checks
// that it refused and that no byte of the whole buffer changed.
template <class Call>
void ExpectRefused(const char* what, size_t length, Call call) {
    std::vector<uint8_t> buffer(length + GuardBytes, Sentinel);
    const bool succeeded = call(buffer.data(), length);
    if (succeeded) std::fprintf(stderr, "not refused: %s (%zu bytes)\n", what, length);
    CHECK(!succeeded);
    for (uint8_t byte : buffer) CHECK(byte == Sentinel);
}

}  // namespace

int main() {
    // Each writer takes exactly its field's width; any other is refused, nothing written.
    for (size_t length : {size_t{0}, size_t{1}, size_t{3}, size_t{5}, size_t{8}}) {
        ExpectRefused("put_32 export", length, [](uint8_t* bytes, size_t n) {
            return brook_rust_diagnostics_panic_journal_put_u32(LendMutable(bytes, n), Value32).succeeded;
        });
    }
    for (size_t length : {size_t{0}, size_t{1}, size_t{4}, size_t{7}, size_t{9}}) {
        ExpectRefused("put_64 export", length, [](uint8_t* bytes, size_t n) {
            return brook_rust_diagnostics_panic_journal_put_u64(LendMutable(bytes, n), Value64).succeeded;
        });
    }
    CHECK(!brook_rust_diagnostics_panic_journal_put_u32(LendMutable(nullptr, 4), Value32).succeeded);
    CHECK(!brook_rust_diagnostics_panic_journal_put_u64(LendMutable(nullptr, 8), Value64).succeeded);

    // The readers answer zero for a buffer shorter than the field or a null pointer with a length.
    const uint8_t ones[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    CHECK(brook_rust_diagnostics_panic_journal_get_u32(Lend(ones, 3)) == 0);
    // A longer buffer is read at its start, as the original read through a pointer.
    CHECK(brook_rust_diagnostics_panic_journal_get_u32(Lend(ones, 5)) == 0x01010101u);
    CHECK(brook_rust_diagnostics_panic_journal_get_u32(Lend(ones, 4)) == 0x01010101u);
    CHECK(brook_rust_diagnostics_panic_journal_get_u32(Lend(nullptr, 4)) == 0);
    CHECK(brook_rust_diagnostics_panic_journal_get_u64(Lend(ones, 7)) == 0);
    CHECK(brook_rust_diagnostics_panic_journal_get_u64(Lend(ones, 9)) == 0x0101010101010101ull);
    CHECK(brook_rust_diagnostics_panic_journal_get_u64(Lend(ones, 8)) == 0x0101010101010101ull);
    CHECK(brook_rust_diagnostics_panic_journal_get_u64(Lend(nullptr, 8)) == 0);

    // The facade reports each refusal it can still produce, so a facade that dropped the export's
    // result and returned true would be caught here, not by parity.
    CHECK(!brook::rust_facade::PanicJournalPut32(nullptr, Value32));
    CHECK(!brook::rust_facade::PanicJournalPut64(nullptr, Value64));
    CHECK(brook::rust_facade::PanicJournalGet32(nullptr) == 0);
    CHECK(brook::rust_facade::PanicJournalGet64(nullptr) == 0);

    // Uninitialized output: heap buffers that were never written are filled completely, and equal what
    // the C++ original writes into a sentinel-filled one.
    {
        std::unique_ptr<uint8_t[]> raw(new uint8_t[4]);
        CHECK(brook::rust_facade::PanicJournalPut32(raw.get(), Value32));
        uint8_t expected[4];
        std::memset(expected, Sentinel, sizeof expected);
        brook::PanicJournalPut32(expected, Value32);
        CHECK(std::memcmp(raw.get(), expected, 4) == 0);
        CHECK(brook::rust_facade::PanicJournalGet32(raw.get()) == Value32);
    }
    {
        std::unique_ptr<uint8_t[]> raw(new uint8_t[8]);
        CHECK(brook::rust_facade::PanicJournalPut64(raw.get(), Value64));
        uint8_t expected[8];
        std::memset(expected, Sentinel, sizeof expected);
        brook::PanicJournalPut64(expected, Value64);
        CHECK(std::memcmp(raw.get(), expected, 8) == 0);
        CHECK(brook::rust_facade::PanicJournalGet64(raw.get()) == Value64);
    }

    std::puts("test_panic_journal_boundary: ok");
    return 0;
}
