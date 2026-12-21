#pragma once
// Live-only variations for the original TRIM parity suite. The golden generator and its seed
// never change. The more expensive bitmap/image cases get a bounded share of the live budget.
#include "Ext2TrimPlanCorpus.h"

namespace brook::ext2_trim_parity {

constexpr uint64_t LiveSeed = 0x657874326c697665ULL; // "ext2live"
constexpr uint64_t LiveImagePeriod = 128;

inline Spec LiveSpec(SplitMix64& rng, uint64_t index) {
    Spec s;
    const uint64_t slot = index % LiveImagePeriod;
    if (slot == 0) {
        constexpr uint32_t Configs[] = {GroupBlocks + 8, 3 * GroupBlocks - 100};
        constexpr uint32_t Minimums[] = {1, 2, 3, 5, 64, GroupBlocks};
        s.kind = KindScan;
        s.scan.blocks = Configs[rng.NextBelow(2)];
        s.scan.minBlocks = Minimums[rng.NextBelow(6)];
        Mutation m;
        m.region = uint8_t(1 + rng.NextBelow(3));
        m.group = uint32_t(rng.NextBelow(4));
        const uint32_t span = m.region == RegionSuper ? (rng.NextBelow(2) ? 128 : 1024) : m.region == RegionDescriptor ? 32 : 40;
        m.index = uint32_t(rng.NextBelow(span));
        m.flip = uint8_t(1u << rng.NextBelow(8));
        s.scan.mutation = m;
        s.scan.failReadAt = rng.NextBelow(8) == 0 ? uint32_t(1 + rng.NextBelow(10)) : 0;
        s.scan.failEmitAt = rng.NextBelow(8) == 0 ? uint32_t(1 + rng.NextBelow(3)) : 0;
    } else if (slot == 1) {
        s.kind = KindValidate;
        s.seed = rng.Next();
    } else if (slot == 2) {
        s.kind = KindPayloadsWide;
        // GenerateWide only uses the index modulo 7; keep that variation for the full u64 budget.
        s.wide = GenerateWide(rng, int(index % 7));
    } else if (slot % 8 == 3) {
        s.kind = KindPayloads;
        s.seed = rng.Next();
    } else switch (index % 3) {
    case 0: {
        s.kind = KindParse;
        const char* bases[] = {"run\n", "dry-run\n", "run 1 524288\n", "dry-run 5 10\n", "run 1 0\n", "run 524289\n", "run 5 3\n"};
        const std::string base = bases[rng.NextBelow(sizeof bases / sizeof bases[0])];
        s.parse.text = MutateRequest(base, rng);
        break;
    }
    case 1: {
        s.kind = KindPayloadLimit;
        constexpr uint16_t Supports[] = {0, 1, 0x0003, 0x8001, 0x4000, 0xfffe, 0xffff, 0x0100, 0x0101};
        constexpr uint16_t Limits[] = {0, 1, 2, 8, 0x00ff, 0x7fff, 0x8000, 0xfffe, 0xffff};
        constexpr uint32_t Sizes[] = {0, 1, 511, 512, 513, 1024};
        s.limit.support = uint16_t(rng.NextBelow(2) ? rng.NextU32() : Supports[rng.NextBelow(sizeof Supports / sizeof Supports[0])]);
        s.limit.limit = uint16_t(rng.NextBelow(2) ? rng.NextU32() : Limits[rng.NextBelow(sizeof Limits / sizeof Limits[0])]);
        s.limit.size = Sizes[rng.NextBelow(sizeof Sizes / sizeof Sizes[0])];
        // Preserve payload limit's actual support/limit word distribution; some cases also
        // exercise arbitrary initialized identify bytes, as the fixed corpus does.
        s.limit.noise = rng.NextBelow(4) == 0;
        if (s.limit.noise) {
            s.limit.identify.resize(s.limit.size);
            for (uint8_t& byte : s.limit.identify) byte = uint8_t(rng.NextU32());
        }
        break;
    }
    default: {
        s.kind = KindPlanTrim;
        s.plan.payloadBlocks = uint16_t(rng.NextBelow(3) ? 1 + rng.NextBelow(130) : rng.NextU32());
        s.plan.identifyLimit = uint16_t(rng.NextBelow(3) ? 1 + rng.NextBelow(130) : rng.NextU32());
        s.plan.dma = rng.Next();
        switch (rng.NextBelow(3)) { case 0: s.plan.dma &= 0xffffffffull; break; case 1: s.plan.dma &= ~uint64_t(1); break; default: break; }
        s.plan.dma64 = rng.NextBelow(2) != 0;
        break;
    }
    }
    return s;
}

template<class Visit>
void ForEachLiveSpec(uint64_t count, Visit visit) {
    SplitMix64 rng(LiveSeed);
    for (uint64_t i = 0; i < count; ++i) visit(LiveSpec(rng, i));
}

} // namespace brook::ext2_trim_parity
