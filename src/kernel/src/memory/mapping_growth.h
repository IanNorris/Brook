#pragma once
#include "mapping_ranges.h"
#include "debug_reply.h"

namespace brook {
// Lifetime counts in 4 KiB pages, shared by CLONE_VM. No virtual addresses,
// caller identities or mapping references. All access requires AS.mutation.
struct MappingGrowth {
    enum class Method : uint8_t { Other, NvDri, NvPrime };
    enum Placement : unsigned { Automatic, Hinted, Low32, Fixed };
    struct Extents {
        uint64_t calls, pages;
        void Add(uint64_t n) { ++calls; pages+=n; }
    };
    struct Advance {
        Extents extents;
        uint64_t cursorPages; // includes skipped ranges, excludes the inherited/image floor
        void Add(uint64_t n,uint64_t delta) { extents.Add(n); cursorPages+=delta; }
    };
    struct Cause {
        Extents extents;
        uint64_t exact512;
        void Add(uint64_t n) { extents.Add(n); exact512+=n==512; }
    };
    Extents creates[4];
    Advance advancing[3]; // automatic, hinted, moved mremap
    Cause kinds[8];       // MappingKind, advancing creates only
    Cause nv[2];          // subset of Device: DevNvDri, NvPrime
    Extents removes;      // successful removal requests, including holes
    uint64_t createSizes[7], removeSizes[7], hinted512;
    static unsigned SizeBin(uint64_t n) {
        return n<=32 ? 0 : n<=256 ? 1 : n<512 ? 2 : n==512 ? 3 : n==513 ? 4 : n<=1024 ? 5 : 6;
    }
    void Create(uint64_t length,uint64_t cursor,uint64_t end,MappingKind kind,
                Method method,bool fixed,bool low32,bool hint) {
        const auto place=fixed ? Fixed : low32 ? Low32 : hint ? Hinted : Automatic;
        const uint64_t pages=length>>12;
        creates[place].Add(pages);
        if (place>Hinted || end<=cursor) return;
        advancing[place].Add(pages,(end-cursor)>>12);
        ++createSizes[SizeBin(pages)];
        if (place==Hinted && pages==512) ++hinted512;
        static_assert(unsigned(MappingKind::Pageable)==7);
        if (unsigned(kind)<8) kinds[unsigned(kind)].Add(pages);
        if (kind==MappingKind::Device && method!=Method::Other)
            nv[method==Method::NvPrime].Add(pages);
    }
    void Move(uint64_t length,uint64_t advance) {
        advancing[2].Add(length>>12,advance>>12);
    }
    void Remove(uint64_t pages) {
        removes.Add(pages);
        ++removeSizes[SizeBin(pages)];
    }
};
static_assert(sizeof(MappingGrowth)<=512);

// The two empty objects occupy no storage in uninstrumented builds.
template<bool Enabled> struct MappingGrowthPolicy : MappingGrowth {
    using Source = Method;
};
template<> struct MappingGrowthPolicy<false> {
    struct Source { void operator=(MappingGrowth::Method) {} };
    void Create(uint64_t,uint64_t,uint64_t,MappingKind,Source,bool,bool,bool) {}
    void Move(uint64_t,uint64_t) {}
    void Remove(uint64_t) {}
};
#ifdef BROOK_HOST_TEST
using ActiveMappingGrowth = MappingGrowthPolicy<true>;
#else
using ActiveMappingGrowth = MappingGrowthPolicy<DebugChannelSupportsAuthentication>;
#endif
}
