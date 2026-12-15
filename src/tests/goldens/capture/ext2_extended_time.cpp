// Capture program for src/kernel/src/ext2_extended_time.h.
// golden-source: src/kernel/src/ext2_extended_time.h
// usage: capture <source-sha256-hex> <output.bin>
#include <cstdint>
#include <initializer_list>
#include "GoldenWriter.h"
#include "ext2_extended_time.h"

using namespace brook;
using namespace brook::golden;

namespace {
constexpr uint64_t CorpusSeed = 0x6578743274696d65ULL;  // "ext2time"
constexpr int RandomCasesPerKind = 4000;
constexpr uint8_t KindDecode = 0;
constexpr uint8_t KindEncode = 1;

void CaptureDecode(GoldenWriter& w, uint32_t base, uint32_t extra) {
    Ext2ExtendedTime out{};
    const bool ok = Ext2ExtendedTimeDecode(base, extra, out);
    w.Add(Record().U8(KindDecode).U32(base).U32(extra).Bool(ok).I64(ok ? out.seconds : 0).U32(ok ? out.nanoseconds : 0));
}

void CaptureEncode(GoldenWriter& w, int64_t seconds, uint32_t nanoseconds) {
    uint32_t base = 0xdeadbeefu, extra = 0xcafef00du;  // sentinels show whether failure leaves outputs alone
    const bool ok = Ext2ExtendedTimeEncode({seconds, nanoseconds}, base, extra);
    w.Add(Record().U8(KindEncode).I64(seconds).U32(nanoseconds).Bool(ok).U32(base).U32(extra));
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    GoldenWriter w(argv[1], CorpusSeed);
    SplitMix64 rng(CorpusSeed);
    for (uint32_t base : EdgeU32) for (uint32_t extra : EdgeU32) CaptureDecode(w, base, extra);
    // Nanosecond limit is 999999999, which is extra >> 2; probe both sides of it.
    for (uint32_t nanos : {0u, 1u, 999999999u, 1000000000u, 1073741823u})
        for (uint32_t epoch = 0; epoch < 4; epoch++) CaptureDecode(w, 0x12345678u, (nanos << 2) | epoch);
    for (int i = 0; i < RandomCasesPerKind; i++) {
        // Separate statements: argument evaluation order is unspecified, so two RNG calls
        // in one argument list would give different corpora under clang and GCC.
        const uint32_t base = rng.NextU32();
        const uint32_t extra = rng.NextU32();
        CaptureDecode(w, base, extra);
    }
    for (int64_t s : EdgeI64) for (uint32_t n : {0u, 1u, 999999999u, 1000000000u, 0xffffffffu}) CaptureEncode(w, s, n);
    for (int64_t s : {-2147483648LL, -2147483649LL, 15032385535LL, 15032385536LL}) CaptureEncode(w, s, 0);
    for (int i = 0; i < RandomCasesPerKind; i++) {
        // Bias seconds towards the valid -2^31 .. 15032385535 window, plus margin either side.
        const int64_t s = int64_t(rng.NextBelow(15032385535ULL + 2147483648ULL + 2000)) - 2147483648LL - 1000;
        CaptureEncode(w, s, uint32_t(rng.NextBelow(1000000100ULL)));
    }
    w.WriteTo(argv[2]);
    return 0;
}
