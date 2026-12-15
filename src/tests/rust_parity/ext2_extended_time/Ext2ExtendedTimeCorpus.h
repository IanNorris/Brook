#pragma once
// Corpus and record layout for ext2 extended timestamps, shared by the golden capture
// (src/tests/goldens/capture/ext2_extended_time.cpp) and the parity test (main.cpp), so a
// parity case and a golden record are the same bytes.
#include <cstdint>
#include <initializer_list>

#include "GoldenWriter.h"

namespace brook::ext2_extended_time_parity {

constexpr uint64_t CorpusSeed = 0x6578743274696d65ULL;  // "ext2time"
// Random cases per kind in the golden; parity runs BROOK_PARITY_CASES per kind instead.
constexpr uint64_t GoldenRandomCasesPerKind = 4000;
constexpr uint8_t KindDecode = 0;
constexpr uint8_t KindEncode = 1;
// Pre-set encode outputs; a failed encode must leave them as they were.
constexpr uint32_t BaseSentinel = 0xdeadbeefu;
constexpr uint32_t ExtraSentinel = 0xcafef00du;
// The encodable seconds window (-2^31 .. 15032385535) and the margin drawn either side of it.
constexpr int64_t EarliestEncodableSeconds = -2147483648LL;
constexpr int64_t LatestEncodableSeconds = 15032385535LL;
constexpr int64_t RandomSecondsMargin = 1000;
// Nanoseconds are drawn a little past one second so the failure path is covered.
constexpr uint64_t RandomNanosecondsBound = 1000000100ULL;

struct DecodeInputs {
    uint32_t base;
    uint32_t extra;
};

struct EncodeInputs {
    int64_t seconds;
    uint32_t nanoseconds;
};

inline golden::Record DecodeInputsRecord(const DecodeInputs& inputs) {
    return golden::Record().U8(KindDecode).U32(inputs.base).U32(inputs.extra);
}

// Decode record = inputs, whether it succeeded, then the time (zero after a failure).
inline golden::Record DecodeOutcomeRecord(const DecodeInputs& inputs, bool succeeded, int64_t seconds,
                                          uint32_t nanoseconds) {
    return DecodeInputsRecord(inputs).Bool(succeeded).I64(succeeded ? seconds : 0).U32(succeeded ? nanoseconds : 0);
}

inline golden::Record EncodeInputsRecord(const EncodeInputs& inputs) {
    return golden::Record().U8(KindEncode).I64(inputs.seconds).U32(inputs.nanoseconds);
}

// Encode record = inputs, whether it succeeded, then the output fields (sentinels after a failure).
inline golden::Record EncodeOutcomeRecord(const EncodeInputs& inputs, bool succeeded, uint32_t base,
                                          uint32_t extra) {
    return EncodeInputsRecord(inputs).Bool(succeeded).U32(base).U32(extra);
}

// Every decode case, then every encode case: edge values first, then random draws from one
// generator. Each RNG draw is its own statement (argument evaluation order is unspecified).
template <class VisitDecode, class VisitEncode>
void ForEachCase(uint64_t randomCasesPerKind, VisitDecode visitDecode, VisitEncode visitEncode) {
    golden::SplitMix64 random(CorpusSeed);
    for (uint32_t base : golden::EdgeU32) {
        for (uint32_t extra : golden::EdgeU32) visitDecode(DecodeInputs{base, extra});
    }
    // The nanosecond limit is 999999999, which is extra >> 2; probe both sides of it.
    for (uint32_t nanoseconds : {0u, 1u, 999999999u, 1000000000u, 1073741823u}) {
        for (uint32_t epoch = 0; epoch < 4; epoch++) visitDecode(DecodeInputs{0x12345678u, (nanoseconds << 2) | epoch});
    }
    for (uint64_t index = 0; index < randomCasesPerKind; index++) {
        const uint32_t base = random.NextU32();
        const uint32_t extra = random.NextU32();
        visitDecode(DecodeInputs{base, extra});
    }
    for (int64_t seconds : golden::EdgeI64) {
        for (uint32_t nanoseconds : {0u, 1u, 999999999u, 1000000000u, 0xffffffffu}) {
            visitEncode(EncodeInputs{seconds, nanoseconds});
        }
    }
    for (int64_t seconds : {EarliestEncodableSeconds, EarliestEncodableSeconds - 1, LatestEncodableSeconds,
                            LatestEncodableSeconds + 1}) {
        visitEncode(EncodeInputs{seconds, 0});
    }
    const uint64_t secondsSpan = uint64_t(LatestEncodableSeconds - EarliestEncodableSeconds) + 2 * RandomSecondsMargin;
    for (uint64_t index = 0; index < randomCasesPerKind; index++) {
        const int64_t seconds = int64_t(random.NextBelow(secondsSpan)) + EarliestEncodableSeconds - RandomSecondsMargin;
        const uint32_t nanoseconds = uint32_t(random.NextBelow(RandomNanosecondsBound));
        visitEncode(EncodeInputs{seconds, nanoseconds});
    }
}

}  // namespace brook::ext2_extended_time_parity
