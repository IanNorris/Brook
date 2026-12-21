#pragma once
#include <cstdint>
#include "GoldenWriter.h"
#include "seek_position.h"

namespace brook::seek_corpus {
using golden::Record;
using golden::SplitMix64;
constexpr uint64_t Seed = 0x7365656b706f7331ULL;
constexpr uint64_t LiveSeed = 0x7365656b706f7332ULL;
constexpr uint32_t RandomGoldenCases = 4096;
constexpr uint64_t Max = uint64_t(INT64_MAX);
constexpr uint64_t Sentinel = 0x5a5a5a5a5a5a5a5aULL;
constexpr uint64_t Bases[] = {0, 1, 2, 4096, Max/2, Max-1, Max, Max+1, UINT64_MAX-1, UINT64_MAX};
constexpr int64_t Deltas[] = {INT64_MIN, INT64_MIN+1, -4096, -2, -1, 0, 1, 2, 4096, INT64_MAX-1, INT64_MAX};
struct Case { uint64_t base; int64_t delta; };
inline Record Inputs(Case c) { Record r; r.U64(c.base).I64(c.delta); return r; }
inline bool Cpp(uint64_t base, int64_t delta, uint64_t& result) { return SeekPosition(base, delta, result); }
template<class Impl>
Record Run(Case c, Impl impl) {
    uint64_t result = Sentinel;
    const bool succeeded = impl(c.base,c.delta,result);
    Record r = Inputs(c);
    return r.Bool(succeeded).U64(result);
}
inline Case RandomCase(SplitMix64& random) {
    const uint64_t base = random.NextBelow(2) == 0 ? random.Next() : Bases[random.NextBelow(sizeof Bases / sizeof Bases[0])];
    int64_t delta = 0;
    const uint32_t kind = uint32_t(random.NextBelow(5));
    if (kind == 0) delta = Deltas[random.NextBelow(sizeof Deltas / sizeof Deltas[0])];
    else if (kind == 1 && base <= Max) delta = int64_t(Max-base);
    else if (kind == 2 && base <= Max) delta = -int64_t(base);
    else {
        delta = int64_t(random.Next() & Max);
        if (random.NextBelow(2)) delta = -delta;
    }
    return {base,delta};
}
template<class Visit>
void ForEachGolden(Visit visit) {
    for (uint64_t base : Bases) {
        for (int64_t delta : Deltas) visit(Case{base,delta});
        if (base <= Max) {
            visit(Case{base,int64_t(Max-base)});
            visit(Case{base,-int64_t(base)});
            if (base) visit(Case{base,int64_t(Max-base+1)});
            if (base < Max) visit(Case{base,-int64_t(base+1)});
        }
    }
    SplitMix64 random(Seed);
    for (uint32_t i=0;i<RandomGoldenCases;++i) visit(RandomCase(random));
}
template<class Visit>
void ForEachLive(uint64_t count, Visit visit) {
    SplitMix64 random(LiveSeed);
    for (uint64_t i=0;i<count;++i) visit(RandomCase(random));
}
} // namespace brook::seek_corpus
