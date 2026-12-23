// The last-log encode export's refusals and its uninitialized output (#104), called directly
// through the generated header: inputs the void C++ original could not report (or crashed on)
// are refused, and a refused encode leaves every byte of the lent file untouched. Valid inputs
// are covered by parity_lastlog_format.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "brook_rust.h"
#include "lastlog_format.h"
#include "rust_facade/LastLogFormat.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "CHECK failed %s:%d %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

namespace {

constexpr uint8_t Sentinel = 0xa5;
constexpr size_t GuardBytes = 16;

struct Lent {
    BrookRustForeignBytesMut file;
    BrookRustForeignBytes bootId;
    BrookRustForeignBytes payload;
};

BrookRustForeignBytes Bytes(const void* pointer, size_t length) {
    return BrookRustForeignBytes{static_cast<const uint8_t*>(pointer), length};
}

// Runs the export on a sentinel-filled buffer (file plus guards) and checks it refused without
// writing anything. `lend` picks the lent ranges from the buffer and the inputs.
template <class Lend>
void ExpectRefused(const char* what, Lend lend) {
    std::vector<uint8_t> buffer(brook::LastLogFileBytes + GuardBytes, Sentinel);
    const char bootId[] = "boot";
    const std::vector<uint8_t> payload(64, 'p');
    const Lent lent = lend(buffer.data(), bootId, payload.data());
    const BrookRustLastLogEncodeOutcome outcome =
        brook_rust_diagnostics_last_log_format_encode(lent.file, 1, lent.bootId, lent.payload);
    if (outcome.succeeded) std::fprintf(stderr, "not refused: %s\n", what);
    CHECK(!outcome.succeeded);
    for (uint8_t byte : buffer) CHECK(byte == Sentinel);
}

}  // namespace

int main() {
    using brook::LastLogBootIdBytes;
    using brook::LastLogFileBytes;
    using brook::LastLogPayloadMax;

    ExpectRefused("file one byte short", [](uint8_t* file, const char* boot, const uint8_t* body) {
        return Lent{{file, LastLogFileBytes - 1}, Bytes(boot, 4), Bytes(body, 64)};
    });
    ExpectRefused("file one byte long", [](uint8_t* file, const char* boot, const uint8_t* body) {
        return Lent{{file, LastLogFileBytes + 1}, Bytes(boot, 4), Bytes(body, 64)};
    });
    ExpectRefused("null file", [](uint8_t*, const char* boot, const uint8_t* body) {
        return Lent{{nullptr, LastLogFileBytes}, Bytes(boot, 4), Bytes(body, 64)};
    });
    ExpectRefused("null payload with a length", [](uint8_t* file, const char* boot, const uint8_t*) {
        return Lent{{file, LastLogFileBytes}, Bytes(boot, 4), Bytes(nullptr, 5)};
    });
    ExpectRefused("payload inside the file", [](uint8_t* file, const char* boot, const uint8_t*) {
        return Lent{{file, LastLogFileBytes}, Bytes(boot, 4), Bytes(file + 100, 50)};
    });
    ExpectRefused("payload overlapping the file's first byte", [](uint8_t* file, const char* boot, const uint8_t*) {
        return Lent{{file + 8, LastLogFileBytes}, Bytes(boot, 4), Bytes(file, 9)};
    });
    ExpectRefused("boot id inside the file", [](uint8_t* file, const char*, const uint8_t* body) {
        return Lent{{file, LastLogFileBytes}, Bytes(file + LastLogFileBytes - 2, 4), Bytes(body, 64)};
    });
    ExpectRefused("boot id past its bound", [](uint8_t* file, const char*, const uint8_t* body) {
        static const char longId[] = "0123456789abcdef0123456789abcdef!";
        return Lent{{file, LastLogFileBytes}, Bytes(longId, LastLogBootIdBytes + 1), Bytes(body, 64)};
    });
    {
        // The payload is lent unclamped from a real buffer of that size.
        std::vector<uint8_t> big(LastLogPayloadMax + 1, 'x');
        ExpectRefused("payload past the maximum", [&](uint8_t* file, const char* boot, const uint8_t*) {
            return Lent{{file, LastLogFileBytes}, Bytes(boot, 4), Bytes(big.data(), big.size())};
        });
    }

    // The facade reports refusals: a facade that dropped the export's result and returned true
    // would pass parity (the C++ original never fails), so its false is checked here.
    {
        std::vector<uint8_t> buffer(LastLogFileBytes + GuardBytes, Sentinel);
        const bool encoded =
            brook::rust_facade::LastLogEncode(buffer.data(), 1, "boot", buffer.data() + 100, 50);
        CHECK(!encoded);
        for (uint8_t byte : buffer) CHECK(byte == Sentinel);
        CHECK(!brook::rust_facade::LastLogEncode(nullptr, 1, "boot", buffer.data(), 50));
    }

    // A payload ending exactly where the file starts touches it without overlapping: accepted.
    {
        std::vector<uint8_t> buffer(64 + LastLogFileBytes, 'q');
        uint8_t* file = buffer.data() + 64;
        const BrookRustLastLogEncodeOutcome outcome = brook_rust_diagnostics_last_log_format_encode(
            {file, LastLogFileBytes}, 2, Bytes("boot", 4), Bytes(buffer.data(), 64));
        CHECK(outcome.succeeded);
        CHECK(brook::LastLogDecode(file, LastLogFileBytes).valid);
    }

    // Uninitialized output: a heap buffer that was never written is filled completely and equals
    // what the C++ original writes into a zeroed one.
    {
        std::unique_ptr<uint8_t[]> raw(new uint8_t[LastLogFileBytes]);
        const char text[] = "written into uninitialized memory\n";
        const auto* payload = reinterpret_cast<const uint8_t*>(text);
        CHECK(brook::rust_facade::LastLogEncode(raw.get(), 9, "boot-c", payload, sizeof text - 1));
        std::vector<uint8_t> expected(LastLogFileBytes, 0);
        CHECK(brook::LastLogEncode(expected.data(), 9, "boot-c", payload, sizeof text - 1));
        CHECK(std::memcmp(raw.get(), expected.data(), LastLogFileBytes) == 0);
        const brook::LastLogRecord record = brook::rust_facade::LastLogDecode(raw.get(), LastLogFileBytes);
        CHECK(record.valid && record.sequence == 9 && std::strcmp(record.bootId, "boot-c") == 0);
    }

    std::puts("test_lastlog_format_boundary: ok");
    return 0;
}
