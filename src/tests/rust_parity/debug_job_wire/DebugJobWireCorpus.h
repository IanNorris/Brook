#pragma once
// Corpus and record encoding for debug_job_wire.h, shared by the golden capture
// (src/tests/goldens/capture/debug_job_wire.cpp) and the parity test (main.cpp here), so a parity case
// and a golden record are the same bytes.
//
// A case is one request buffer. Its record is the buffer (u32 size, then its bytes), then what
// DebugJobDecode returned and left in its DebugJobRequest (Encode below). The request starts filled
// with sentinels, so a call that writes some fields and then fails shows in the record. Pointers are
// recorded as offsets into the buffer.
#include <cstdint>
#include <string>
#include <vector>

#include "GoldenWriter.h"
#include "debug_job_wire.h"

namespace brook::debug_job_corpus {

constexpr uint64_t CorpusSeed = 0x646a6f6277697231ULL;  // "djobwir1"
constexpr unsigned RandomCases = 4000;
constexpr uint32_t ScalarSentinel = 0xa5a5a5a5u;
// The table's sizes (DebugJobRequest::argv and ::env).
constexpr uint32_t TableSlots = 64;
// Offsets recorded for a pointer that is still the sentinel, or that is outside the buffer.
constexpr uint32_t SentinelOffset = 0xffffffffu;
constexpr uint32_t OutsideOffset = 0xfffffffeu;

using Bytes = std::vector<uint8_t>;

// A pointer value no real buffer has (the request is filled with it before each call).
inline const char* SentinelPointer() { return reinterpret_cast<const char*>(uintptr_t(0x5a5a5a5a5a5a5a5aULL)); }

inline DebugJobRequest SentinelRequest() {
    DebugJobRequest request;
    request.uid = request.argc = request.envc = request.taskLimit = ScalarSentinel;
    for (uint32_t slot = 0; slot < TableSlots; slot++) request.argv[slot] = request.env[slot] = SentinelPointer();
    request.cwd = SentinelPointer();
    return request;
}

// One call: the return value and the request after it.
struct Outcome {
    bool succeeded = false;
    DebugJobRequest request = SentinelRequest();
};

inline Outcome CallOriginal(const uint8_t* bytes, uint32_t size) {
    Outcome outcome;
    outcome.succeeded = DebugJobDecode(bytes, size, &outcome.request);
    return outcome;
}

inline uint32_t OffsetOf(const char* pointer, const uint8_t* bytes, uint32_t size) {
    if (pointer == SentinelPointer()) return SentinelOffset;
    const uintptr_t at = reinterpret_cast<uintptr_t>(pointer), base = reinterpret_cast<uintptr_t>(bytes);
    return at >= base && at - base < size ? uint32_t(at - base) : OutsideOffset;
}

// Leading slots that no longer hold the sentinel (the decoder fills them in order), then their offsets.
inline void EncodeTable(golden::Record& record, const char* const* table, const uint8_t* bytes, uint32_t size) {
    uint32_t written = 0;
    while (written < TableSlots && table[written] != SentinelPointer()) written++;
    record.U8(uint8_t(written));
    for (uint32_t slot = 0; slot < written; slot++) record.U32(OffsetOf(table[slot], bytes, size));
}

inline golden::Record InputsRecord(const Bytes& request) {
    golden::Record record;
    record.U32(uint32_t(request.size()));
    for (uint8_t byte : request) record.U8(byte);
    return record;
}

// `bytes` is where the call read the request (its offsets are relative to it).
inline golden::Record Encode(const Bytes& request, const uint8_t* bytes, const Outcome& outcome) {
    golden::Record record = InputsRecord(request);
    const uint32_t size = uint32_t(request.size());
    const DebugJobRequest& out = outcome.request;
    record.Bool(outcome.succeeded).U32(out.uid).U32(out.argc).U32(out.envc).U32(out.taskLimit);
    EncodeTable(record, out.argv, bytes, size);
    record.U32(OffsetOf(out.cwd, bytes, size));
    EncodeTable(record, out.env, bytes, size);
    return record;
}

// The capture: the C++ original on the request in its own vector.
inline golden::Record Run(const Bytes& request) {
    return Encode(request, request.data(), CallOriginal(request.data(), uint32_t(request.size())));
}

// --- building requests --------------------------------------------------------------------------

struct Shape {
    char version = '1';
    uint32_t uid = 1000, taskLimit = 0;
    std::vector<std::string> arguments = {"/bin/test"};
    std::string cwd = "/data/home";
    std::vector<std::string> environment;
    // Counts written in the header; by default the real ones.
    int64_t argcOverride = -1, envcOverride = -1;
};

inline void PutWord(Bytes& bytes, uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) bytes.push_back(uint8_t(value >> shift));
}

inline Bytes Build(const Shape& shape) {
    Bytes bytes = {'B', 'J', '0', uint8_t(shape.version)};
    PutWord(bytes, shape.uid);
    PutWord(bytes, shape.argcOverride >= 0 ? uint32_t(shape.argcOverride) : uint32_t(shape.arguments.size()));
    PutWord(bytes, shape.envcOverride >= 0 ? uint32_t(shape.envcOverride) : uint32_t(shape.environment.size()));
    if (shape.version == '2') PutWord(bytes, shape.taskLimit);
    auto put = [&](const std::string& text) {
        bytes.insert(bytes.end(), text.begin(), text.end());
        bytes.push_back(0);
    };
    for (const auto& argument : shape.arguments) put(argument);
    put(shape.cwd);
    for (const auto& variable : shape.environment) put(variable);
    return bytes;
}

inline std::vector<std::string> Numbered(const std::string& prefix, unsigned count) {
    std::vector<std::string> values;
    for (unsigned index = 0; index < count; index++) values.push_back(prefix + std::to_string(index));
    return values;
}

// Each RNG draw is its own statement (argument evaluation order is unspecified).
inline Bytes RandomRequest(golden::SplitMix64& random) {
    Shape shape;
    const uint64_t versionPick = random.NextBelow(3);
    shape.version = versionPick == 2 ? '2' : '1';
    const uint64_t uidPick = random.NextBelow(4);
    shape.uid = uidPick == 0 ? 0 : (uidPick == 1 ? 1000 : (uidPick == 2 ? 1 : 999));
    const uint64_t limitPick = random.NextBelow(1100);
    shape.taskLimit = uint32_t(limitPick);
    const uint64_t argumentCount = random.NextBelow(6) + 1;
    shape.arguments.clear();
    for (uint64_t index = 0; index < argumentCount; index++) {
        const uint64_t length = random.NextBelow(8);
        std::string text = index == 0 ? "/" : "";
        for (uint64_t at = 0; at < length; at++) {
            const uint64_t byte = random.NextBelow(254) + 1;
            text.push_back(char(byte));
        }
        shape.arguments.push_back(text);
    }
    const uint64_t environmentCount = random.NextBelow(4);
    for (uint64_t index = 0; index < environmentCount; index++) {
        const uint64_t form = random.NextBelow(4);
        shape.environment.push_back(form == 0 ? "PATH=/bin" : (form == 1 ? "_x9=1" : (form == 2 ? "9X=1" : "NAME")));
    }
    Bytes bytes = Build(shape);
    // Mutate one byte in 60% of cases: replace, insert or delete.
    if (random.NextBelow(100) < 60) {
        const uint64_t where = random.NextBelow(bytes.size());
        const uint64_t value = random.NextBelow(256);
        const uint64_t how = random.NextBelow(3);
        if (how == 0) bytes[where] = uint8_t(value);
        else if (how == 1) bytes.insert(bytes.begin() + long(where), uint8_t(value));
        else bytes.erase(bytes.begin() + long(where));
    }
    return bytes;
}

template <class Visit>
void ForEachCase(Visit visit) {
    // The host test's request, and every prefix of it (all too short or unterminated).
    Shape base;
    base.arguments = {"/bin/test", "quotes ' \" ; $()\n"};
    base.environment = {"CUSTOM=hello\nworld"};
    const Bytes valid = Build(base);
    for (size_t size = 0; size <= valid.size(); size++) visit(Bytes(valid.begin(), valid.begin() + long(size)));
    // Every byte of it set to 0, 0xff and '/'; then one byte appended.
    for (size_t at = 0; at < valid.size(); at++)
        for (uint8_t value : {uint8_t(0), uint8_t(0xff), uint8_t('/')}) {
            Bytes changed = valid;
            changed[at] = value;
            visit(changed);
        }
    for (uint8_t extra : {uint8_t(0), uint8_t('x')}) {
        Bytes longer = valid;
        longer.push_back(extra);
        visit(longer);
    }
    // Header fields.
    for (char version : {'0', '1', '2', '3'})
        for (uint32_t uid : {0u, 1u, 999u, 1000u, 1001u, 0xffffffffu})
            for (uint32_t limit : {0u, 1u, 2u, 1022u, 1023u, 1024u, 0xffffffffu}) {
                Shape shape = base;
                shape.version = version;
                shape.uid = uid;
                shape.taskLimit = limit;
                visit(Build(shape));
                if (version != '2') break;
            }
    // Counts around the table size, real and overstated or understated in the header.
    for (unsigned argc : {0u, 1u, 2u, 63u, 64u, 65u})
        for (unsigned envc : {0u, 1u, 63u, 64u, 65u})
            for (int lie : {0, -1, 1}) {
                Shape shape;
                shape.arguments = Numbered("/a", argc);
                shape.environment = Numbered("V=", envc);
                if (lie != 0) shape.argcOverride = int64_t(argc) + lie;
                visit(Build(shape));
                if (lie != 0) {
                    shape.argcOverride = -1;
                    shape.envcOverride = int64_t(envc) + lie;
                    visit(Build(shape));
                }
            }
    // The '/' rules and environment names.
    for (const char* first : {"/", "/x", "x", "", "//"})
        for (const char* cwd : {"/", "/d", "d", ""}) {
            Shape shape;
            shape.arguments = {first};
            shape.cwd = cwd;
            visit(Build(shape));
        }
    for (const char* variable : {"A=", "a=1", "_=", "Z9_=x", "9A=1", "=x", "A", "A-B=1", "A B=1", "AB",
                                        "\x80=1", "A\x80=1", "", "A==", "PATH=/bin:/usr/bin"}) {
        Shape shape;
        shape.environment = {variable};
        visit(Build(shape));
        shape.environment = {"OK=1", variable};
        visit(Build(shape));
    }
    // Sizes around DebugJobMaxRequest (32768): a long argument pads the request.
    for (int delta : {-1, 0, 1}) {
        Shape shape;
        const size_t fixed = Build(shape).size();
        shape.arguments.push_back(std::string(size_t(int64_t(DebugJobMaxRequest) + delta) - fixed - 1, 'p'));
        visit(Build(shape));
    }
    golden::SplitMix64 random(CorpusSeed);
    for (unsigned index = 0; index < RandomCases; index++) visit(RandomRequest(random));
}

}  // namespace brook::debug_job_corpus
