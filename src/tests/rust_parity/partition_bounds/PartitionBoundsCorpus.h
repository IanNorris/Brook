#pragma once
// Synthetic sectors and byte spans only. Preserve the complete output array, including the
// caller's sentinel entries after an early refusal or a protective/extended layout.
#include <cstdint>
#include "GoldenWriter.h"
#include "partition_bounds.h"

namespace brook::partition_bounds_corpus {
using golden::Record;
using golden::SplitMix64;
constexpr uint64_t Seed = 0x6d62727061727431ULL;
constexpr uint64_t LiveSeed = 0x6d62727061727432ULL;
constexpr unsigned GoldenRandomCases = 4096;
constexpr size_t SectorBytes = 512, EntryCount = 4;
constexpr uint64_t FirstSentinel = 0x5a5a5a5a5a5a5a5aULL;
constexpr uint64_t CountSentinel = 0x6969696969696969ULL;

struct Entry {
    uint8_t type = 0, boot = 0;
    uint32_t first = 0, count = 0;
};
struct Spec {
    bool hasSector = true, hasOutput = true, signature = true, aliasSpan = false;
    uint64_t disk = 100000;
    Entry entries[EntryCount]{};
    uint64_t start = 4096, size = 10000, offset = 9999, requested = 900;
};

inline Record Inputs(const Spec& s) {
    Record r;
    r.Bool(s.hasSector).Bool(s.hasOutput).Bool(s.signature).Bool(s.aliasSpan).U64(s.disk);
    for (const auto& e : s.entries) r.U8(e.type).U8(e.boot).U32(e.first).U32(e.count);
    return r.U64(s.start).U64(s.size).U64(s.offset).U64(s.requested);
}
inline void Put32(uint8_t* out,uint32_t value) {
    for (unsigned i=0;i<4;++i) out[i]=uint8_t(value>>(8*i));
}
struct CppImpl {
    static int Partitions(const uint8_t* sector,uint64_t disk,MbrPartition* out) {
        return MbrPartitions(sector,disk,out);
    }
    static bool Span(uint64_t start,uint64_t size,uint64_t offset,uint64_t requested,
                     uint64_t& physical,uint64_t& amount) {
        return PartitionIoSpan(start,size,offset,requested,physical,amount);
    }
};

template<class Impl>
Record Run(const Spec& s) {
    uint8_t sector[SectorBytes]{};
    if (s.signature) { sector[510]=0x55; sector[511]=0xaa; }
    for (size_t i=0;i<EntryCount;++i) {
        auto* e=sector+446+i*16;
        e[0]=s.entries[i].boot; e[4]=s.entries[i].type;
        Put32(e+8,s.entries[i].first);
        Put32(e+12,s.entries[i].count);
    }
    MbrPartition out[EntryCount];
    for (auto& p : out) p={FirstSentinel,CountSentinel};
    const int result=Impl::Partitions(s.hasSector?sector:nullptr,s.disk,s.hasOutput?out:nullptr);
    Record r=Inputs(s);
    r.I64(result);
    for (const auto& p : out) r.U64(p.first).U64(p.count);
    uint64_t physical=FirstSentinel,amount=CountSentinel;
    const bool succeeded=Impl::Span(s.start,s.size,s.offset,s.requested,physical,s.aliasSpan?physical:amount);
    return r.Bool(succeeded).U64(physical).U64(s.aliasSpan?physical:amount);
}

inline Spec RandomCase(SplitMix64& rng,uint64_t index) {
    Spec s;
    for (size_t i=0;i<EntryCount;++i) {
        s.entries[i].type=rng.NextBelow(4)?0x83:0;
        s.entries[i].boot=rng.NextBelow(2)?0x80:0;
        s.entries[i].first=uint32_t(2048+i*4096+rng.NextBelow(512));
        s.entries[i].count=uint32_t(1+rng.NextBelow(2048));
    }
    const size_t slot=rng.NextBelow(EntryCount);
    auto& e=s.entries[slot];
    constexpr uint8_t types[]={0,1,5,0x0c,0x0f,0x83,0x85,0xee,0xff};
    constexpr uint32_t edges[]={0,1,2,0x7fffffff,0x80000000,0xfffffffe,0xffffffff};
    switch (index%12) {
        case 0: break;
        case 1: e.type=0x83; e.boot=uint8_t(rng.Next()); break;
        case 2: e.type=types[rng.NextBelow(sizeof(types))]; break;
        case 3: s.entries[0]={0x83,0,2048,4096}; s.entries[1]={0x83,0,3072,10}; break;
        case 4: e.type=0x83; e.first=edges[rng.NextBelow(sizeof(edges)/sizeof(edges[0]))]; break;
        case 5: s.signature=false; break;
        case 6: e.type=0; e.boot=1; e.first=UINT32_MAX; break;
        case 7: s.disk=UINT64_MAX; e.type=0x83; e.first=UINT32_MAX; e.count=UINT32_MAX; break;
        case 8: e.type=types[rng.NextBelow(sizeof(types))]; e.boot=1; break;
        case 9: s.disk=rng.NextBelow(16000); break;
        case 10: s.hasSector=rng.NextBelow(2); s.hasOutput=rng.NextBelow(2); break;
        case 11: e.type=0x83; e.count=edges[rng.NextBelow(sizeof(edges)/sizeof(edges[0]))]; break;
    }
    s.aliasSpan=index%23==0;
    s.start=rng.Next(); s.size=rng.Next(); s.offset=rng.Next(); s.requested=rng.Next();
    switch (index%5) {
        case 0: s.offset=s.size; break;
        case 1: s.start=UINT64_MAX-10; s.offset=0; s.size=100; s.requested=11; break;
        case 2: s.start=4096; s.size=10000; s.offset=rng.NextBelow(10001); break;
        case 3: s.start=UINT64_MAX-10; s.offset=20; s.size=100; break;
        default: break;
    }
    return s;
}

template<class Visit>
void ForEachGolden(Visit visit) {
    Spec s;
    s.signature=false; visit(s);
    s.signature=true; s.entries[0]={0x0c,0,2048,90000}; visit(s);
    s.disk=1000; visit(s);
    s.disk=100000; s.entries[1]={0x83,0,2200,1000}; visit(s);
    s.entries[1]={}; s.entries[0].type=0xee; visit(s);
    s.entries[0].type=0x0c; s.entries[0].boot=1; visit(s);
    for (uint8_t type : {uint8_t(0),uint8_t(5),uint8_t(0xf),uint8_t(0x85),uint8_t(0xee),uint8_t(0x83)}) {
        s=Spec{}; s.entries[0]={0x83,0,1,10}; s.entries[1]={type,1,20,10}; visit(s);
    }
    // Adjacent limits, sparse entries, unsupported types after a completed prefix, and null requests.
    s=Spec{}; s.entries[0]={0x83,0,1,10}; s.entries[3]={0x83,0x80,11,10}; s.disk=21; visit(s);
    s.entries[3].first=10; visit(s);
    s.entries[3].first=11; s.disk=20; visit(s);
    s.hasSector=false; visit(s); s.hasSector=true; s.hasOutput=false; visit(s);
    for (uint64_t disk : {uint64_t(0),uint64_t(1),uint64_t(UINT32_MAX),uint64_t(UINT32_MAX)+1,UINT64_MAX}) {
        for (uint32_t first : {0u,1u,UINT32_MAX}) {
            for (uint32_t count : {0u,1u,UINT32_MAX}) {
                s=Spec{}; s.disk=disk; s.entries[0]={0x83,0,first,count}; visit(s);
            }
        }
    }
    s=Spec{}; s.offset=10000; visit(s); s.offset=10001; visit(s);
    s.start=UINT64_MAX-10; s.size=100; s.offset=20; s.requested=1; visit(s);
    s.offset=0; s.requested=11; visit(s); s.requested=10; visit(s);
    s.start=UINT64_MAX; s.size=0; s.offset=0; s.requested=UINT64_MAX; visit(s);
    s=Spec{}; s.aliasSpan=true; visit(s); s.start=UINT64_MAX-10; s.size=100; s.offset=0; s.requested=11; visit(s);
    s.start=0; s.size=UINT64_MAX; s.requested=UINT64_MAX; visit(s);
    SplitMix64 rng(Seed);
    for (uint64_t i=0;i<GoldenRandomCases;++i) visit(RandomCase(rng,i));
}

template<class Visit>
void ForEachLive(uint64_t count,Visit visit) {
    SplitMix64 rng(LiveSeed);
    for (uint64_t i=0;i<count;++i) visit(RandomCase(rng,i));
}
} // namespace brook::partition_bounds_corpus
