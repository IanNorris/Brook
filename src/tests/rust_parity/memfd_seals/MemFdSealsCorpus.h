#pragma once
// Exhaust the admitted seal bitsets, additions, representative mapping counts and permissions.
// Output records include the complete seal state and the mapping's maximum permission mask.
#include <cstdint>
#include "GoldenWriter.h"
#include "memfd_seals.h"

namespace brook::memfd_corpus {
using golden::Record;
using golden::SplitMix64;
constexpr uint64_t Seed = 0x6d656d6664736561ULL; // "memfdsea"
constexpr uint64_t LiveSeed = 0x6d656d66646c6976ULL; // "memfdliv"
constexpr uint32_t RandomGoldenCases = 4096;
constexpr uint32_t SealBits = 16;
constexpr uint64_t Counts[] = {0, 1, 2, UINT64_MAX - 1, UINT64_MAX};
constexpr uint64_t Sizes[] = {0, 1, 4095, 4096, 4097, uint64_t(INT64_MAX), UINT64_MAX - 1, UINT64_MAX};
constexpr uint64_t Additions[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 31, 0x80000000u, UINT64_MAX};
constexpr uint32_t Protections[] = {0, 1, 2, 3, 4, 5, 6, 7, UINT32_MAX};
enum class Kind : uint8_t { Add, Write, Resize, Mapping };
struct Case {
    Kind kind = Kind::Add;
    MemFdSealState state{0,0};
    uint64_t first = 0, second = 0;
    bool flag = false;
    uint32_t protection = 0, maximum = 0;
};
inline Record Inputs(const Case& c) {
    Record r;
    r.U8(uint8_t(c.kind)).U32(c.state.bits).U64(c.state.mappings)
        .U64(c.first).U64(c.second).Bool(c.flag).U32(c.protection).U32(c.maximum);
    return r;
}
struct CppImpl {
    static int Add(MemFdSealState& state, uint64_t additions, bool writable) { return MemFdAddSeals(state, additions, writable); }
    static int Write(const MemFdSealState& state, uint64_t size, uint64_t end) { return MemFdSealedWrite(state,size,end); }
    static int Resize(const MemFdSealState& state, uint64_t oldSize, uint64_t newSize) { return MemFdSealedResize(state,oldSize,newSize); }
    static int Mapping(MemFdSealState& state, bool shared, uint32_t protection, uint32_t* maximum) { return MemFdAdmitMapping(state,shared,protection,maximum); }
};
template<class Impl>
Record Run(const Case& c) {
    auto state = c.state;
    uint32_t maximum = c.maximum;
    int result = 0;
    switch (c.kind) {
    case Kind::Add: result = Impl::Add(state,c.first,c.flag); break;
    case Kind::Write: result = Impl::Write(state,c.first,c.second); break;
    case Kind::Resize: result = Impl::Resize(state,c.first,c.second); break;
    case Kind::Mapping: result = Impl::Mapping(state,c.flag,c.protection,&maximum); break;
    }
    Record r = Inputs(c);
    return r.I64(result).U32(state.bits).U64(state.mappings).U32(maximum);
}
inline Case RandomCase(SplitMix64& random, uint64_t index) {
    Case c;
    c.kind = Kind(index % 4);
    c.state.bits = uint32_t(random.NextBelow(SealBits));
    c.state.mappings = random.NextBelow(2) == 0 ? Counts[random.NextBelow(sizeof Counts / sizeof Counts[0])] : random.Next();
    if (c.kind == Kind::Add) {
        c.first = random.NextBelow(2) == 0 ? random.NextBelow(SealBits) : random.Next();
        c.flag = random.NextBelow(2) != 0;
    } else if (c.kind == Kind::Mapping) {
        c.flag = random.NextBelow(2) != 0;
        c.protection = random.NextU32();
        c.maximum = random.NextU32();
    } else {
        c.first = random.NextBelow(2) == 0 ? Sizes[random.NextBelow(sizeof Sizes / sizeof Sizes[0])] : random.Next();
        c.second = random.NextBelow(3) == 0 ? c.first : random.Next();
    }
    return c;
}
template<class Visit>
void ForEachGolden(Visit visit) {
    for (uint32_t bits=0;bits<SealBits;++bits) for (uint64_t mappings : Counts) {
        for (uint64_t addition : Additions) for (bool writable : {false,true})
            visit(Case{Kind::Add,{bits,mappings},addition,0,writable});
        for (uint64_t size : Sizes) for (uint64_t target : Sizes) {
            visit(Case{Kind::Write,{bits,mappings},size,target});
            visit(Case{Kind::Resize,{bits,mappings},size,target});
        }
        for (bool shared : {false,true}) for (uint32_t protection : Protections) for (uint32_t maximum : Protections)
            visit(Case{Kind::Mapping,{bits,mappings},0,0,shared,protection,maximum});
    }
    SplitMix64 rng(Seed);
    for (uint32_t i=0;i<RandomGoldenCases;++i) visit(RandomCase(rng,i));
}
template<class Visit>
void ForEachLive(uint64_t count, Visit visit) {
    SplitMix64 rng(LiveSeed);
    for (uint64_t i=0;i<count;++i) visit(RandomCase(rng,i));
}
} // namespace brook::memfd_corpus
