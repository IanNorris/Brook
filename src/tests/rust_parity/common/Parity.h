#pragma once
// Differential parity harness: run the C++ and the Rust implementation of one
// module on the same inputs and compare their outputs byte for byte, and replay
// a frozen golden file against Rust once the C++ side is gone.
// See docs/brook/RustGoldens.md ("Parity tests").
//
// A parity test is one executable (registered with add_parity_test in
// src/tests/host/CMakeLists.txt) whose main() returns brook::parity::Main(...):
//
//   no arguments        compare mode: the suite's Compare function draws cases
//                       (edge values first, then CaseCount() random cases) and
//                       calls CHECK_PARITY on each;
//   --golden <file> --sha256 <hex>
//                       replay mode: the file's sha256 must equal the digest recorded in
//                       goldens/rust/GoldenDigests.sha256 (add_parity_test passes it), then every record of
//                       a golden captured from C++ (scripts/rust_golden.py) is handed to the suite's Replay
//                       function, which decodes the inputs, runs Rust and re-encodes the record; it must
//                       equal the golden record. The digest is what makes a frozen golden tamper-evident
//                       once the C++ that produced it is gone.
//
// Outputs are encoded with brook::golden::Record (GoldenWriter.h), the same
// encoder the golden captures use, so a parity case and a golden record are the
// same bytes and one encoder function serves capture, compare and replay.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "GoldenWriter.h"
#include "Sha256.h"

namespace brook::parity {

using golden::Record;
using Bytes = std::vector<uint8_t>;

// Cases per compare run unless BROOK_PARITY_CASES says otherwise; the stress
// variant of every parity test sets 1000000.
constexpr uint64_t DefaultCaseCount = 20000;
// Upper bound on BROOK_PARITY_CASES: a typo (an extra zero or two) should fail,
// not run for hours.
constexpr uint64_t MaximumCaseCount = 100000000;
// Bytes of a record shown in a difference report, from the first difference on.
constexpr size_t ShownBytes = 32;
// Bytes shown before the first difference, for context.
constexpr size_t ContextBytes = 8;
constexpr int ExitPass = 0;
constexpr int ExitDifference = 1;
constexpr int ExitUsage = 2;

[[noreturn]] inline void Fail(const std::string& why) {
    std::fprintf(stderr, "parity: %s\n", why.c_str());
    std::exit(ExitUsage);
}

// Random-case count: BROOK_PARITY_CASES (a positive decimal integer) or the default.
inline uint64_t CaseCount() {
    const char* text = std::getenv("BROOK_PARITY_CASES");
    if (text == nullptr || *text == '\0') return DefaultCaseCount;
    char* end = nullptr;
    errno = 0;
    const unsigned long long value = std::strtoull(text, &end, 10);
    // strtoull skips leading whitespace and accepts a sign; only plain digits are a count.
    const bool startsWithDigit = text[0] >= '0' && text[0] <= '9';
    if (errno != 0 || *end != '\0' || !startsWithDigit || value == 0 || value > MaximumCaseCount) {
        Fail(std::string("BROOK_PARITY_CASES must be a decimal count from 1 to ") +
             std::to_string(MaximumCaseCount) + ", got '" + text + "'");
    }
    return value;
}

// "aa bb cc" for bytes [begin, end), with "..." markers where the dump is cut.
inline std::string HexSpan(const Bytes& bytes, size_t begin, size_t end) {
    std::string text = begin > 0 ? "... " : "";
    char cell[4];
    for (size_t index = begin; index < end && index < bytes.size(); index++) {
        std::snprintf(cell, sizeof cell, "%02x", bytes[index]);
        text += cell;
        if (index + 1 < end && index + 1 < bytes.size()) text += ' ';
    }
    if (end < bytes.size()) text += " ...";
    return text;
}

// Offset of the first differing byte; the shorter length if one is a prefix of
// the other; SIZE_MAX if equal.
inline size_t FirstDifference(const Bytes& left, const Bytes& right) {
    const size_t shared = left.size() < right.size() ? left.size() : right.size();
    for (size_t index = 0; index < shared; index++) {
        if (left[index] != right[index]) return index;
    }
    return left.size() == right.size() ? SIZE_MAX : shared;
}

// Counts cases and differences for one run and prints the first difference.
class ParityRun {
public:
    // unit names what is counted: "case" in compare mode, "record" in golden replay.
    ParityRun(std::string suite, std::string leftName, std::string rightName, std::string unit = "case")
        : suite_(std::move(suite)), leftName_(std::move(leftName)), rightName_(std::move(rightName)),
          unit_(std::move(unit)) {}

    // One case: inputs describe it in the report; left and right are the two outputs.
    bool Check(const Record& inputs, const Record& left, const Record& right, const char* file, int line) {
        const uint64_t index = cases_++;
        const size_t offset = FirstDifference(left.Bytes(), right.Bytes());
        if (offset == SIZE_MAX) return true;
        if (differences_++ == 0) {
            Report(index, inputs.Bytes(), left.Bytes(), right.Bytes(), offset, file, line);
        }
        return false;
    }

    uint64_t Cases() const { return cases_; }
    uint64_t Differences() const { return differences_; }

    int Finish() const {
        if (cases_ == 0) {
            std::fprintf(stderr, "parity %s: no %ss ran\n", suite_.c_str(), unit_.c_str());
            return ExitDifference;
        }
        if (differences_ != 0) {
            std::fprintf(stderr, "parity %s: FAIL, %llu of %llu %ss differ\n", suite_.c_str(),
                         static_cast<unsigned long long>(differences_), static_cast<unsigned long long>(cases_),
                         unit_.c_str());
            return ExitDifference;
        }
        std::printf("parity %s: OK, %llu %ss (%s == %s)\n", suite_.c_str(),
                    static_cast<unsigned long long>(cases_), unit_.c_str(), leftName_.c_str(), rightName_.c_str());
        return ExitPass;
    }

private:
    void Report(uint64_t index, const Bytes& inputs, const Bytes& left, const Bytes& right, size_t offset,
                const char* file, int line) const {
        const size_t begin = offset > ContextBytes ? offset - ContextBytes : 0;
        std::fprintf(stderr,
                     "parity %s: first difference at %s %llu (%s:%d), output byte %zu\n"
                     "  inputs: %s\n"
                     "  %-6s (%zu bytes): %s\n"
                     "  %-6s (%zu bytes): %s\n",
                     suite_.c_str(), unit_.c_str(), static_cast<unsigned long long>(index), file, line, offset,
                     HexSpan(inputs, 0, ShownBytes).c_str(),
                     leftName_.c_str(), left.size(), HexSpan(left, begin, offset + ShownBytes).c_str(),
                     rightName_.c_str(), right.size(), HexSpan(right, begin, offset + ShownBytes).c_str());
    }

    std::string suite_;
    std::string leftName_;
    std::string rightName_;
    std::string unit_;
    uint64_t cases_ = 0;
    uint64_t differences_ = 0;
};

// CHECK_PARITY(run, inputs, cppOutput, rustOutput): all three are golden::Record.
// Evaluates both outputs, compares their bytes and, on the run's first
// difference, prints the case number, the inputs and both outputs in hex.
#define CHECK_PARITY(run, inputs, cppOutput, rustOutput) \
    (run).Check((inputs), (cppOutput), (rustOutput), __FILE__, __LINE__)

// Reads a field at a time from a golden record, for Replay functions.
class RecordReader {
public:
    explicit RecordReader(const Bytes& bytes) : bytes_(bytes) {}
    uint8_t U8() { Need(1); return bytes_[position_++]; }
    bool Bool() { return U8() != 0; }
    uint32_t U32() { return static_cast<uint32_t>(Little(4)); }
    uint64_t U64() { return Little(8); }
    int64_t I64() { return static_cast<int64_t>(U64()); }
    size_t Remaining() const { return bytes_.size() - position_; }
private:
    void Need(size_t count) const {
        if (Remaining() < count) Fail("golden record shorter than its decoder expects");
    }
    uint64_t Little(size_t count) {
        Need(count);
        uint64_t value = 0;
        for (size_t index = 0; index < count; index++) value |= uint64_t(bytes_[position_++]) << (8 * index);
        return value;
    }
    const Bytes& bytes_;
    size_t position_ = 0;
};

// A golden file as GoldenWriter.h lays it out.
struct GoldenFile {
    uint64_t seed = 0;
    std::vector<Bytes> records;
};

// Widths of the header fields after the source digest, and of each record's length prefix.
constexpr size_t GoldenSeedBytes = sizeof(uint64_t);
constexpr size_t GoldenCountBytes = sizeof(uint64_t);
constexpr size_t RecordLengthBytes = sizeof(uint32_t);
constexpr size_t GoldenSeedOffset = sizeof golden::GoldenMagic + golden::SourceDigestBytes;
constexpr size_t GoldenCountOffset = GoldenSeedOffset + GoldenSeedBytes;
constexpr size_t GoldenHeaderBytes = GoldenCountOffset + GoldenCountBytes;

inline uint64_t LittleAt(const Bytes& bytes, size_t offset, size_t count) {
    uint64_t value = 0;
    for (size_t index = 0; index < count; index++) value |= uint64_t(bytes[offset + index]) << (8 * index);
    return value;
}

// Loads and validates a golden; any framing problem or digest mismatch is a usage
// failure with a message, never a silent short replay. expectedDigest is the
// lower-case hex sha256 of the whole file.
inline GoldenFile LoadGolden(const std::string& path, const std::string& expectedDigest) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) Fail("cannot open golden " + path);
    Bytes data;
    uint8_t buffer[65536];
    size_t got;
    while ((got = std::fread(buffer, 1, sizeof buffer, file)) > 0) data.insert(data.end(), buffer, buffer + got);
    std::fclose(file);
    if (data.size() < GoldenHeaderBytes || std::memcmp(data.data(), golden::GoldenMagic, sizeof golden::GoldenMagic) != 0) {
        Fail(path + ": not a golden file (bad magic or shorter than the header)");
    }
    GoldenFile golden;
    golden.seed = LittleAt(data, GoldenSeedOffset, GoldenSeedBytes);
    const uint64_t count = LittleAt(data, GoldenCountOffset, GoldenCountBytes);
    size_t position = GoldenHeaderBytes;
    for (uint64_t index = 0; index < count; index++) {
        if (data.size() - position < RecordLengthBytes) Fail(path + ": truncated length of record " + std::to_string(index));
        const uint64_t length = LittleAt(data, position, RecordLengthBytes);
        position += RecordLengthBytes;
        if (data.size() - position < length) Fail(path + ": truncated body of record " + std::to_string(index));
        golden.records.emplace_back(data.begin() + position, data.begin() + position + length);
        position += length;
    }
    if (position != data.size()) Fail(path + ": " + std::to_string(data.size() - position) + " bytes after the last record");
    if (golden.records.empty()) Fail(path + ": golden has no records");
    // Framing first: a flipped byte inside a record keeps the framing valid, so only the digest sees it.
    const std::string actualDigest = Sha256Hex(data.data(), data.size());
    if (actualDigest != expectedDigest) {
        Fail(path + ": sha256 mismatch: recorded " + expectedDigest + ", file is " + actualDigest +
             " (the golden changed; if that is intended, recapture and commit goldens/rust/GoldenDigests.sha256)");
    }
    return golden;
}

struct Suite {
    std::string name;
    // Compare mode: draw cases and CHECK_PARITY each one. Empty once the C++ is deleted.
    std::function<void(ParityRun&)> compare;
    // Replay mode (optional): the record Rust produces for the inputs in a golden record.
    std::function<Record(const Bytes& goldenRecord)> replay;
};

// The record Rust must produce for a golden record when the port declares deviations from the C++
// (documented in its parity test, applied to the C++ side of compare mode too). Without one, the
// golden record itself.
using DeclaredDeviations = std::function<Record(const Bytes& goldenRecord)>;

inline int Replay(const Suite& suite, const std::string& path, const std::string& expectedDigest,
                  const DeclaredDeviations& deviations) {
    if (!suite.replay) Fail("suite " + suite.name + " has no golden replay");
    const GoldenFile golden = LoadGolden(path, expectedDigest);
    ParityRun run(suite.name + " golden", deviations ? "golden with deviations" : "golden", "rust", "record");
    for (const Bytes& record : golden.records) {
        Record goldenRecord;
        for (uint8_t byte : record) goldenRecord.U8(byte);
        const Record expected = deviations ? deviations(record) : goldenRecord;
        // A golden record leads with its inputs, so the whole record identifies the case.
        CHECK_PARITY(run, goldenRecord, expected, suite.replay(record));
    }
    return run.Finish();
}

inline int Main(int argc, char** argv, const Suite& suite, const DeclaredDeviations& deviations = {}) {
    if (argc == 5 && std::strcmp(argv[1], "--golden") == 0 && std::strcmp(argv[3], "--sha256") == 0) {
        return Replay(suite, argv[2], argv[4], deviations);
    }
    if (argc != 1) Fail("usage: " + std::string(argv[0]) + " [--golden <file.bin> --sha256 <hex digest>]");
    // After a cutover the C++ is gone and only golden replay remains (add_parity_test GOLDEN_ONLY).
    if (!suite.compare) Fail("suite " + suite.name + " has no compare mode (its C++ was deleted); use --golden");
    ParityRun run(suite.name, "cpp", "rust");
    suite.compare(run);
    return run.Finish();
}

}  // namespace brook::parity
