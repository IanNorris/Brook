// The TPM command writers' refusals and uninitialized output (#109), called directly through the
// generated header and through the facade: a buffer of the wrong size or a null pointer with a length
// is refused, a refused call leaves every byte of the lent buffer untouched, and the facade reports
// the refusal. The C++ original never fails, so parity_tpm_wire has no failing case and cannot see
// this; valid calls are covered there.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "brook_rust.h"
#include "rust_facade/TpmWire.h"
#include "tpm_wire.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "CHECK failed %s:%d %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

namespace {

constexpr uint8_t Sentinel = 0xa5;
constexpr size_t GuardBytes = 16;
constexpr uint32_t Value = 0x01020304;

BrookRustForeignBytesMut Lend(uint8_t* pointer, size_t length) { return BrookRustForeignBytesMut{pointer, length}; }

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
    using namespace brook::tpm;

    // Each command writer takes exactly its command's length; any other is refused, nothing written.
    for (size_t length : {size_t{0}, size_t{HeaderBytes - 1}, size_t{HeaderBytes + 1}, size_t{GetBytes}, size_t{1}}) {
        ExpectRefused("header export", length, [](uint8_t* bytes, size_t n) {
            return brook_rust_security_tpm_wire_header(Lend(bytes, n), 10, 0x145).succeeded;
        });
    }
    for (size_t length : {size_t{0}, size_t{GetBytes - 1}, size_t{GetBytes + 1}, size_t{HeaderBytes}, size_t{ShutdownBytes}}) {
        ExpectRefused("make_get export", length, [](uint8_t* bytes, size_t n) {
            return brook_rust_security_tpm_wire_make_get(Lend(bytes, n), 0x105).succeeded;
        });
    }
    for (size_t length : {size_t{0}, size_t{ShutdownBytes - 1}, size_t{ShutdownBytes + 1}, size_t{GetBytes}, size_t{HeaderBytes}}) {
        ExpectRefused("make_shutdown export", length, [](uint8_t* bytes, size_t n) {
            return brook_rust_security_tpm_wire_make_shutdown(Lend(bytes, n)).succeeded;
        });
    }
    // A null pointer with a length is refused by every writer, with and without a size check.
    CHECK(!brook_rust_security_tpm_wire_put_be(Lend(nullptr, 4), Value).succeeded);
    CHECK(!brook_rust_security_tpm_wire_header(Lend(nullptr, HeaderBytes), 10, 0x145).succeeded);
    CHECK(!brook_rust_security_tpm_wire_make_get(Lend(nullptr, GetBytes), 0x105).succeeded);
    CHECK(!brook_rust_security_tpm_wire_make_shutdown(Lend(nullptr, ShutdownBytes)).succeeded);

    // The facade reports each refusal it can still produce (a null buffer; its lengths are fixed), so a
    // facade that dropped the export's result and returned true would be caught here, not by parity.
    CHECK(!brook::rust_facade::tpm::PutBe(nullptr, 4, Value));
    CHECK(!brook::rust_facade::tpm::Header(nullptr, 10, 0x145));
    // MakeGet and MakeShutdown take a reference to an array of exactly their command's size, so the
    // facade can never lend them a null or a wrong-length buffer: no refusal is reachable through them,
    // and a facade that returned true unconditionally is an equivalent mutant. Their refusals are the
    // direct export calls above, and their true result is checked in the uninitialized-output cases below.
    // PutBe over zero bytes writes nothing and is not a refusal, even for a null pointer.
    CHECK(brook::rust_facade::tpm::PutBe(nullptr, 0, Value));
    {
        std::vector<uint8_t> buffer(GuardBytes, Sentinel);
        CHECK(brook::rust_facade::tpm::PutBe(buffer.data(), 0, Value));
        for (uint8_t byte : buffer) CHECK(byte == Sentinel);
    }

    // Uninitialized output: heap buffers that were never written are filled completely, and equal what
    // the C++ original writes into a sentinel-filled one.
    {
        std::unique_ptr<uint8_t[]> raw(new uint8_t[GetBytes]);
        CHECK(brook::rust_facade::tpm::MakeGet(*reinterpret_cast<uint8_t (*)[GetBytes]>(raw.get()), Property::LockoutCounter));
        uint8_t expected[GetBytes];
        std::memset(expected, Sentinel, sizeof expected);
        brook::tpm::MakeGet(expected, Property::LockoutCounter);
        CHECK(std::memcmp(raw.get(), expected, GetBytes) == 0);
        CHECK(AllowedCommand(raw.get(), GetBytes));
    }
    {
        std::unique_ptr<uint8_t[]> raw(new uint8_t[ShutdownBytes]);
        CHECK(brook::rust_facade::tpm::MakeShutdown(*reinterpret_cast<uint8_t (*)[ShutdownBytes]>(raw.get())));
        CHECK(AllowedCommand(raw.get(), ShutdownBytes));
    }
    {
        std::unique_ptr<uint8_t[]> raw(new uint8_t[HeaderBytes]);
        CHECK(brook::rust_facade::tpm::Header(raw.get(), 10, 0x145));
        uint8_t expected[HeaderBytes];
        std::memset(expected, Sentinel, sizeof expected);
        brook::tpm::Header(expected, 10, 0x145);
        CHECK(std::memcmp(raw.get(), expected, HeaderBytes) == 0);
    }
    {
        std::unique_ptr<uint8_t[]> raw(new uint8_t[6]);
        CHECK(brook::rust_facade::tpm::PutBe(raw.get(), 6, Value));
        const uint8_t expected[6] = {0, 0, 1, 2, 3, 4};
        CHECK(std::memcmp(raw.get(), expected, 6) == 0);
    }

    std::puts("test_tpm_wire_boundary: ok");
    return 0;
}
