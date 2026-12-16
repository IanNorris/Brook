// DebugJobRebuildRequest (src/kernel/src/rust_facade/DebugJobWire.h): the facade's checks on what
// the Rust export returned. A correct export never trips them, so they are tested here with forged
// results (Fable, N911): a refusal of any kind leaves the DebugJobRequest exactly as it was, and
// a success fills only the slots below the counts.
#include <cassert>
#include <cstring>
#include <initializer_list>

#include "rust_facade/DebugJobWire.h"

using brook::DebugJobRequest;
using brook::rust_facade::DebugJobRebuildRequest;

namespace {

// "/bin/true\0/\0A=1\0" after a 16-byte header: argv[0] at 16, the cwd at 26, env[0] at 28.
constexpr uint8_t Request[] = {'B', 'J', '0', '1', 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0,
                               '/', 'b', 'i', 'n', '/', 't', 'r', 'u', 'e', 0, '/', 0, 'A', '=', '1', 0};
constexpr uint32_t RequestBytes = sizeof Request;
constexpr uint16_t ArgumentAt = 16, CwdAt = 26, EnvironmentAt = 28;
constexpr uint32_t Slots = BrookRustDebugJobTableSlots;
const char* const Sentinel = reinterpret_cast<const char*>(uintptr_t(0x5a5a5a5a5a5a5a5aULL));
constexpr uint32_t ScalarSentinel = 0xa5a5a5a5u;

BrookRustDebugJobDecoded ValidResult() {
    BrookRustDebugJobDecoded decoded{};
    decoded.layout.uid = 0;
    decoded.layout.argument_count = 1;
    decoded.layout.environment_count = 1;
    decoded.layout.argument_offsets[0] = ArgumentAt;
    decoded.layout.cwd_offset = CwdAt;
    decoded.layout.environment_offsets[0] = EnvironmentAt;
    decoded.succeeded = true;
    return decoded;
}

DebugJobRequest SentinelRequest() {
    DebugJobRequest request;
    request.uid = request.argc = request.envc = request.taskLimit = ScalarSentinel;
    for (uint32_t slot = 0; slot < Slots; slot++) request.argv[slot] = request.env[slot] = Sentinel;
    request.cwd = Sentinel;
    return request;
}

bool Untouched(const DebugJobRequest& request) {
    const DebugJobRequest sentinel = SentinelRequest();
    return std::memcmp(&request, &sentinel, sizeof request) == 0;
}

// The forged result is refused and the request keeps every sentinel.
void ExpectRefused(const BrookRustDebugJobDecoded& decoded, const uint8_t* bytes = Request,
                   uint32_t size = RequestBytes) {
    DebugJobRequest request = SentinelRequest();
    const bool rebuilt = DebugJobRebuildRequest(bytes, size, decoded, &request);
    assert(!rebuilt && Untouched(request));
    (void)rebuilt;
}

void TheValidResultPointsIntoTheRequest() {
    DebugJobRequest request = SentinelRequest();
    const bool rebuilt = DebugJobRebuildRequest(Request, RequestBytes, ValidResult(), &request);
    assert(rebuilt);
    assert(request.uid == 0 && request.argc == 1 && request.envc == 1 && request.taskLimit == 0);
    assert(request.argv[0] == reinterpret_cast<const char*>(Request + ArgumentAt));
    assert(std::strcmp(request.argv[0], "/bin/true") == 0);
    assert(std::strcmp(request.cwd, "/") == 0);
    assert(std::strcmp(request.env[0], "A=1") == 0);
    for (uint32_t slot = 1; slot < Slots; slot++) assert(request.argv[slot] == Sentinel && request.env[slot] == Sentinel);
    (void)rebuilt;
}

void AFailedResultIsRefused() {
    BrookRustDebugJobDecoded decoded = ValidResult();
    decoded.succeeded = false;
    ExpectRefused(decoded);
}

void CountsAboveTheTablesAreRefused() {
    BrookRustDebugJobDecoded decoded = ValidResult();
    decoded.layout.argument_count = Slots + 1;
    ExpectRefused(decoded);
    decoded = ValidResult();
    decoded.layout.environment_count = Slots + 1;
    ExpectRefused(decoded);
    decoded = ValidResult();
    decoded.layout.argument_count = 0xffffffffu;
    ExpectRefused(decoded);
}

void OffsetsAtOrPastTheSizeAreRefused() {
    for (uint16_t offset : {uint16_t(RequestBytes), uint16_t(RequestBytes + 1), uint16_t(0xffff)}) {
        BrookRustDebugJobDecoded decoded = ValidResult();
        decoded.layout.argument_offsets[0] = offset;
        ExpectRefused(decoded);
        decoded = ValidResult();
        decoded.layout.cwd_offset = offset;
        ExpectRefused(decoded);
        decoded = ValidResult();
        decoded.layout.environment_offsets[0] = offset;
        ExpectRefused(decoded);
    }
    // The last byte is still inside.
    BrookRustDebugJobDecoded decoded = ValidResult();
    decoded.layout.environment_offsets[0] = uint16_t(RequestBytes - 1);
    DebugJobRequest request = SentinelRequest();
    assert(DebugJobRebuildRequest(Request, RequestBytes, decoded, &request));
}

void OffsetsPastTheCountsAreIgnored() {
    BrookRustDebugJobDecoded decoded = ValidResult();
    decoded.layout.argument_offsets[1] = 0xffff;
    decoded.layout.environment_offsets[1] = 0xffff;
    DebugJobRequest request = SentinelRequest();
    assert(DebugJobRebuildRequest(Request, RequestBytes, decoded, &request));
    assert(request.argv[1] == Sentinel && request.env[1] == Sentinel);
}

void NullBuffersAreRefused() {
    ExpectRefused(ValidResult(), nullptr, RequestBytes);
    const bool rebuilt = DebugJobRebuildRequest(Request, RequestBytes, ValidResult(), nullptr);
    assert(!rebuilt);
    (void)rebuilt;
}

}  // namespace

int main() {
    TheValidResultPointsIntoTheRequest();
    AFailedResultIsRefused();
    CountsAboveTheTablesAreRefused();
    OffsetsAtOrPastTheSizeAreRefused();
    OffsetsPastTheCountsAreIgnored();
    NullBuffersAreRefused();
    return 0;
}
