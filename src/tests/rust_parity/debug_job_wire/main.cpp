// Parity for debug_job_wire.h: the C++ original against the Rust port through its facade
// (src/kernel/src/rust_facade/DebugJobWire.h), and the facade against the golden captured from C++.
// The pointer-table example (#113): Rust returns offsets and the facade rebuilds pointers into the
// caller's buffer, so records hold every pointer as its offset into the request (and mark one that
// points outside it). Every call reads its request from the end of readable memory followed by an
// inaccessible page, so reading one byte past `size` faults.
//
// Declared deviation from the C++ original, applied to the C++ outcome in compare mode and to the
// golden record in replay (all four callers in debug_jobs.cpp stop when the decode fails):
//   D1  a refused request leaves *out as it found it. The original wrote uid, argc, envc and
//       taskLimit, and the argv (and cwd, env) pointers it had read, before it knew it would fail.
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

#include "DebugJobWireCorpus.h"
#include "Parity.h"
#include "debug_job_wire.h"
#include "rust_facade/DebugJobWire.h"

using namespace brook::debug_job_corpus;
using brook::parity::Record;

namespace {

// Seed for the random cases compare mode adds to the golden corpus ("djobwir2").
constexpr uint64_t CompareSeed = 0x646a6f6277697232ULL;

// The largest request the corpus builds is one byte over the maximum, to see it refused.
constexpr size_t LargestCaseBytes = size_t{brook::DebugJobMaxRequest} + 1;

// Readable pages, enough for the largest case, followed by one the process cannot touch. Placed
// bytes end at the last readable byte, so any read past them faults instead of reading leftovers.
class GuardedPages {
public:
    GuardedPages() : pageBytes_(static_cast<size_t>(sysconf(_SC_PAGESIZE))) {
        readableBytes_ = (LargestCaseBytes + pageBytes_ - 1) / pageBytes_ * pageBytes_;
        void* mapping = mmap(nullptr, readableBytes_ + pageBytes_, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED) brook::parity::Fail("cannot map the guarded pages");
        mapping_ = static_cast<uint8_t*>(mapping);
        if (mprotect(mapping_ + readableBytes_, pageBytes_, PROT_NONE) != 0) {
            brook::parity::Fail("cannot protect the guard page");
        }
    }
    ~GuardedPages() { munmap(mapping_, readableBytes_ + pageBytes_); }
    GuardedPages(const GuardedPages&) = delete;
    GuardedPages& operator=(const GuardedPages&) = delete;

    // Copies `request` so that its last byte is the last readable one; valid until the next Place.
    const uint8_t* Place(const Bytes& request) {
        if (request.size() > readableBytes_) brook::parity::Fail("case request is longer than the pages");
        uint8_t* start = mapping_ + readableBytes_ - request.size();
        if (!request.empty()) std::memcpy(start, request.data(), request.size());
        return start;
    }

private:
    size_t pageBytes_;
    size_t readableBytes_ = 0;
    uint8_t* mapping_ = nullptr;
};

GuardedPages& Pages() {
    static GuardedPages pages;
    return pages;
}

Outcome CallFacade(const uint8_t* bytes, uint32_t size) {
    Outcome outcome;
    outcome.succeeded = brook::rust_facade::DebugJobDecode(bytes, size, &outcome.request);
    return outcome;
}

// D1 (top of the file) applied to what the C++ original did.
Outcome WithDeclaredDeviations(Outcome original) {
    if (!original.succeeded) original.request = SentinelRequest();
    return original;
}

Record CppOutcome(const Bytes& request) {
    const uint8_t* placed = Pages().Place(request);
    return Encode(request, placed, WithDeclaredDeviations(CallOriginal(placed, uint32_t(request.size()))));
}

Record FacadeOutcome(const Bytes& request) {
    const uint8_t* placed = Pages().Place(request);
    return Encode(request, placed, CallFacade(placed, uint32_t(request.size())));
}

void CheckCase(brook::parity::ParityRun& run, const Bytes& request) {
    CHECK_PARITY(run, InputsRecord(request), CppOutcome(request), FacadeOutcome(request));
}

// Inputs the C++ original cannot take (it dereferences both pointers), so there is nothing to
// compare against: the facade refuses them and writes nothing.
void CheckFacadeOnlyRefusals() {
    Outcome outcome;
    if (brook::rust_facade::DebugJobDecode(nullptr, 0, &outcome.request) ||
        brook::rust_facade::DebugJobDecode(nullptr, brook::DebugJobMaxRequest, &outcome.request)) {
        brook::parity::Fail("the facade accepted a null request");
    }
    const Bytes valid = Build(Shape{});
    if (brook::rust_facade::DebugJobDecode(valid.data(), uint32_t(valid.size()), nullptr)) {
        brook::parity::Fail("the facade accepted a null DebugJobRequest");
    }
    if (Encode(valid, valid.data(), outcome).Bytes() != Encode(valid, valid.data(), Outcome{}).Bytes()) {
        brook::parity::Fail("a refused call wrote the DebugJobRequest");
    }
}

// CaseCount() more random requests, drawn as the golden corpus draws its own but from another seed.
void ForEachRandomCase(brook::parity::ParityRun& run) {
    brook::golden::SplitMix64 random(CompareSeed);
    const uint64_t count = brook::parity::CaseCount();
    for (uint64_t index = 0; index < count; index++) CheckCase(run, RandomRequest(random));
}

void Compare(brook::parity::ParityRun& run) {
    CheckFacadeOnlyRefusals();
    ForEachCase([&](const Bytes& request) { CheckCase(run, request); });
    ForEachRandomCase(run);
}

struct DecodedRecord {
    Bytes request;
    bool succeeded = false;
    uint32_t uid = 0, argc = 0, envc = 0, taskLimit = 0;
    std::vector<uint32_t> argumentOffsets, environmentOffsets;
    uint32_t cwdOffset = 0;
};

std::vector<uint32_t> DecodeTable(brook::parity::RecordReader& reader) {
    std::vector<uint32_t> offsets(reader.U8());
    if (offsets.size() > TableSlots) brook::parity::Fail("golden record with more slots than the table");
    for (uint32_t& offset : offsets) offset = reader.U32();
    return offsets;
}

// Encode's inverse (DebugJobWireCorpus.h), for golden replay.
DecodedRecord Decode(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    DecodedRecord decoded;
    decoded.request.resize(reader.U32());
    for (uint8_t& byte : decoded.request) byte = reader.U8();
    decoded.succeeded = reader.Bool();
    decoded.uid = reader.U32();
    decoded.argc = reader.U32();
    decoded.envc = reader.U32();
    decoded.taskLimit = reader.U32();
    decoded.argumentOffsets = DecodeTable(reader);
    decoded.cwdOffset = reader.U32();
    decoded.environmentOffsets = DecodeTable(reader);
    if (reader.Remaining() != 0) brook::parity::Fail("golden record longer than its decoder expects");
    return decoded;
}

Record Replay(const Bytes& goldenRecord) { return FacadeOutcome(Decode(goldenRecord).request); }

// The pointer an offset was recorded from, relative to `bytes`.
const char* PointerAt(const uint8_t* bytes, uint32_t offset) {
    if (offset == SentinelOffset) return SentinelPointer();
    if (offset == OutsideOffset) brook::parity::Fail("golden record with a pointer outside its request");
    return reinterpret_cast<const char*>(bytes + offset);
}

// The outcome a record describes, its pointers rebuilt against `bytes`.
Outcome OutcomeOf(const DecodedRecord& decoded, const uint8_t* bytes) {
    Outcome outcome;
    outcome.succeeded = decoded.succeeded;
    brook::DebugJobRequest& request = outcome.request;
    request.uid = decoded.uid;
    request.argc = decoded.argc;
    request.envc = decoded.envc;
    request.taskLimit = decoded.taskLimit;
    for (size_t slot = 0; slot < decoded.argumentOffsets.size(); slot++)
        request.argv[slot] = PointerAt(bytes, decoded.argumentOffsets[slot]);
    request.cwd = PointerAt(bytes, decoded.cwdOffset);
    for (size_t slot = 0; slot < decoded.environmentOffsets.size(); slot++)
        request.env[slot] = PointerAt(bytes, decoded.environmentOffsets[slot]);
    return outcome;
}

// The golden record with D1 applied. The decoder must reproduce the record exactly first, so a
// decoding mistake cannot hide behind the deviation.
Record GoldenWithDeclaredDeviations(const Bytes& goldenRecord) {
    const DecodedRecord decoded = Decode(goldenRecord);
    const uint8_t* bytes = decoded.request.data();
    const Outcome recorded = OutcomeOf(decoded, bytes);
    if (Encode(decoded.request, bytes, recorded).Bytes() != goldenRecord) {
        brook::parity::Fail("golden record does not survive Decode then Encode");
    }
    return Encode(decoded.request, bytes, WithDeclaredDeviations(recorded));
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"debug_job_wire", Compare, Replay}, GoldenWithDeclaredDeviations);
}
