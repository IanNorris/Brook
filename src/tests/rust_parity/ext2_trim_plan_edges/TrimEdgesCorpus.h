#pragma once
// Supplemental pure TRIM arithmetic corpus. All payloads go to an initialized host buffer
// and a recording callback, never a device. The wide payload digest covers every submitted byte.
#include <cstdint>
#include <vector>
#include <string>
#include "GoldenWriter.h"
#include "Sha256.h"
#include "../reference/ssd_trim_plan.h"

namespace brook::trim_edges {

// The C++ reference copy of the planner (task #60); the RustImpl in main.cpp converts to the kernel types.
using namespace brook::cpp_reference;
using golden::Record;
constexpr uint64_t Seed=0x7472696d65646765ULL;
constexpr uint64_t LiveSeed=0x7472696d65646766ULL;
constexpr uint32_t WideScratch=(uint32_t(UINT16_MAX)+1)*TrimPayloadBlockBytes;
constexpr uint64_t WideSectors=uint64_t(UINT16_MAX)*64*TrimEntryMaxSectors+1;
enum class Kind:uint8_t { Inside, Payload };
struct Spec {
    Kind kind=Kind::Inside;
    TrimRange range{},bounds{};
    TrimRange reserved{};
    bool hasRange=true, nullReserved=false;
    uint32_t reservedCount=0, scratchBytes=512;
    uint16_t identifyLimit=1;
};
struct Submission { uint16_t blocks; std::string digest; };
struct Outcome { bool accepted=false; std::vector<Submission> submitted; };
inline Record Inputs(const Spec& s) {
    return Record().U8(uint8_t(s.kind)).U64(s.range.lba).U64(s.range.sectors)
        .U64(s.bounds.lba).U64(s.bounds.sectors).U64(s.reserved.lba).U64(s.reserved.sectors)
        .Bool(s.hasRange).Bool(s.nullReserved).U32(s.reservedCount).U32(s.scratchBytes).U32(s.identifyLimit);
}
inline Record Encode(const Spec& s,const Outcome& outcome) {
    Record r=Inputs(s);
    r.Bool(outcome.accepted).U32(uint32_t(outcome.submitted.size()));
    for (const auto& submit:outcome.submitted) {
        r.U32(submit.blocks);
        for (char c:submit.digest) r.U8(uint8_t(c));
    }
    return r;
}
struct CppImpl {
    static bool Inside(TrimRange range,TrimRange bounds) { return brook::cpp_reference::TrimRangeInside(range,bounds); }
    template<class Submit> static bool Payload(const Spec& s,uint8_t* scratch,Submit submit) {
        return brook::cpp_reference::TrimVisitPayloads(s.hasRange?&s.range:nullptr,s.hasRange?1:0,s.bounds,
            s.nullReserved?nullptr:&s.reserved,s.reservedCount,scratch,s.scratchBytes,s.identifyLimit,submit);
    }
};
template<class Impl> Outcome Run(const Spec& s) {
    Outcome out;
    if (s.kind==Kind::Inside) { out.accepted=Impl::Inside(s.range,s.bounds); return out; }
    std::vector<uint8_t> scratch(s.scratchBytes,0xa5);
    out.accepted=Impl::Payload(s,scratch.data(),[&](uint16_t blocks) {
        out.submitted.push_back({blocks,parity::Sha256Hex(scratch.data(),size_t(blocks)*TrimPayloadBlockBytes)});
        return true;
    });
    return out;
}
template<class Visit> void ForEachFixed(Visit visit) {
    for (TrimRange bounds: {TrimRange{0,TrimLbaLimit},TrimRange{TrimLbaLimit-8,8},
                            TrimRange{TrimLbaLimit,1},TrimRange{UINT64_MAX-1,4},TrimRange{0,0}}) {
        for (TrimRange range: {TrimRange{TrimLbaLimit-1,1},TrimRange{TrimLbaLimit-1,2},
                              TrimRange{TrimLbaLimit,1},TrimRange{UINT64_MAX,2},TrimRange{0,0}}) {
            Spec s; s.bounds=bounds; s.range=range; visit(s);
        }
    }
    Spec s; s.kind=Kind::Payload; s.range={TrimLbaLimit-1,1}; s.bounds={0,TrimLbaLimit}; visit(s);
    s.range={TrimLbaLimit-1,2}; visit(s);
    s.range={UINT64_MAX,2}; visit(s);
    s.range={2048,8}; s.reservedCount=1; s.reserved={2048,0}; visit(s);
    s.reserved={TrimLbaLimit,1}; visit(s);
    s.reserved={UINT64_MAX,2}; visit(s);
    s.reserved={2056,1}; visit(s);
    s.nullReserved=true; s.hasRange=false; visit(s); // declared refusal difference, no payloads
    s.hasRange=true; visit(s);
    s=Spec{}; s.kind=Kind::Payload; s.bounds={0,TrimLbaLimit}; s.range={1,WideSectors};
    s.scratchBytes=WideScratch; s.identifyLimit=UINT16_MAX; visit(s);
}
template<class Visit> void ForEachLive(uint64_t count,Visit visit) {
    golden::SplitMix64 rng(LiveSeed);
    for (uint64_t i=0;i<count;++i) {
        Spec s;
        const uint64_t edge=TrimLbaLimit-rng.NextBelow(1024);
        s.bounds={edge,rng.NextBelow(2048)};
        const uint64_t offset=rng.NextBelow(2048);
        s.range={edge+offset,rng.NextBelow(1024)};
        if (i%4==0) s.range.lba=rng.Next();
        visit(s);
    }
}
} // namespace brook::trim_edges
