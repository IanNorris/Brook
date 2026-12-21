#pragma once
// Synthetic initialized images only. Capture and replay share their deterministic descriptions.
#include <cstdint>
#include <cstring>
#include "GoldenWriter.h"
#define BROOK_HOST_TEST 1
#include "signal_fp_state.h"

namespace brook::signal_fp_corpus {
using golden::Record;
using golden::SplitMix64;
constexpr uint64_t Seed = 0x6670737461746531ULL;
constexpr uint64_t LiveSeed = 0x6670737461746532ULL;
constexpr unsigned GoldenRandomCases = 2048;
constexpr size_t ImageBytes = sizeof(SignalFpImage);
constexpr uint8_t Sentinel = 0x5a;
constexpr uint32_t NoReservedByte = UINT32_MAX;

enum class Kind : uint8_t { Import, Export, Metadata, Reset, Address, Size };
struct Spec {
    Kind kind = Kind::Import;
    uint64_t features = 7;
    uint32_t mask = 0xffff;
    uint32_t mxcsr = 0x1fa0;
    uint64_t advertised = 7, present = 7, compacted = 0;
    uint32_t magic = SIGNAL_FP_MAGIC1, trailer = SIGNAL_FP_MAGIC2;
    uint32_t stateSize = 832, extendedSize = 836, bytes = 836;
    uint32_t reserved = NoReservedByte;
    uint8_t pattern = 0xa5;
    uint64_t address = 0x10000, frameBytes = 440;
};

inline Record Inputs(const Spec& s) {
    return Record().U8(uint8_t(s.kind)).U64(s.features).U32(s.mask).U32(s.mxcsr)
        .U64(s.advertised).U64(s.present).U64(s.compacted).U32(s.magic).U32(s.trailer)
        .U32(s.stateSize).U32(s.extendedSize).U32(s.bytes).U32(s.reserved).U8(s.pattern)
        .U64(s.address).U64(s.frameBytes);
}

inline SignalFpImage Input(const Spec& s) {
    SignalFpImage image;
    // Every byte has a defined value. Distinct ranges exercise full-image normalization.
    for (size_t i = 0; i < ImageBytes; ++i)
        image.data[i] = uint8_t(s.pattern + i % 251);
    SignalFpPut<uint32_t>(image.data,24,s.mxcsr);
    SignalFpPut<uint64_t>(image.data,512,s.present);
    if (s.kind != Kind::Export) {
        memset(image.data+528,0,48);
        SignalFpPut<uint32_t>(image.data,464,s.magic);
        SignalFpPut<uint32_t>(image.data,468,s.extendedSize);
        SignalFpPut<uint64_t>(image.data,472,s.advertised);
        SignalFpPut<uint32_t>(image.data,480,s.stateSize);
        SignalFpPut<uint64_t>(image.data,520,s.compacted);
        if (s.reserved < 48) image.data[528+s.reserved] = 1;
        if (s.stateSize >= 576 && s.stateSize <= ImageBytes-4)
            SignalFpPut<uint32_t>(image.data,s.stateSize,s.trailer);
    }
    return image;
}

struct CppImpl {
    static bool Import(SignalFpImage& out,const SignalFpImage& in,const Spec& s) {
        return SignalFpImport(out,in.data,s.bytes,s.features,s.mask);
    }
    static bool Export(SignalFpImage& out,const SignalFpImage& in,const Spec& s) {
        return SignalFpExport(out,in.data,s.features,s.mask);
    }
    static bool Metadata(const SignalFpImage& in,uint64_t features,size_t& size) {
        return SignalFpExtendedMetadata(in.data,features,size);
    }
    static void Reset(SignalFpImage& out) { SignalFpReset(out.data); }
    static uint64_t Address(uint64_t base,size_t bytes) { return SignalFpUserAddress(base,bytes); }
    static size_t Size(uint64_t features) { return SignalFpStateSize(features); }
};

template<class Impl>
Record Run(const Spec& s) {
    Record r = Inputs(s);
    if (s.kind == Kind::Size) return r.U64(Impl::Size(s.features));
    if (s.kind == Kind::Address) return r.U64(Impl::Address(s.address,s.frameBytes));
    const auto in = Input(s);
    if (s.kind == Kind::Metadata) {
        size_t size = 0;
        const bool accepted = Impl::Metadata(in,s.features,size);
        return r.Bool(accepted).U64(size);
    }
    SignalFpImage out;
    memset(out.data,Sentinel,ImageBytes);
    if (s.kind == Kind::Reset) Impl::Reset(out);
    else if (s.kind == Kind::Import) r.Bool(Impl::Import(out,in,s));
    else r.Bool(Impl::Export(out,in,s));
    for (uint8_t byte : out.data) r.U8(byte);
    return r;
}

inline Spec RandomFrame(SplitMix64& rng,uint64_t index) {
    Spec s;
    s.features = rng.NextBelow(2) ? 7 : 3;
    s.advertised = s.features;
    s.stateSize = uint32_t(SignalFpStateSize(s.features));
    s.extendedSize = s.bytes = s.stateSize+4;
    s.present = rng.NextBelow(8) & s.features;
    s.pattern = uint8_t(rng.Next());
    s.mask = rng.NextBelow(2) ? 0xffff : 0xffbf;
    s.mxcsr = rng.NextU32() & s.mask;
    // Independently vary ordinary format fields in initialized synthetic fixtures.
    constexpr uint32_t sizes[] = {0, 575, 576, 577, 831, 832, 833, UINT32_MAX};
    switch (index % 12) {
        case 0: break;
        case 1: s.magic ^= 1; break;
        case 2: s.trailer ^= 1; break;
        case 3: s.mxcsr |= ~s.mask; break;
        case 4: s.stateSize = sizes[rng.NextBelow(sizeof(sizes)/sizeof(sizes[0]))]; break;
        case 5: s.bytes = uint32_t(rng.NextBelow(s.extendedSize)); break;
        case 6: s.present = rng.Next(); break;
        case 7: s.advertised = rng.Next(); break;
        case 8: s.compacted = rng.Next(); break;
        case 9: s.reserved = uint32_t(rng.NextBelow(48)); break;
        case 10: s.extendedSize = uint32_t(rng.Next()); break;
        case 11: s.features = rng.Next(); break;
    }
    return s;
}

template<class Visit>
void ForEachGolden(Visit visit) {
    Spec s;
    visit(s);
    for (uint64_t features : {uint64_t(0),uint64_t(3),uint64_t(7),uint64_t(8),UINT64_MAX}) {
        for (uint64_t present = 0; present < 8; ++present) {
            s = Spec{}; s.features = features; s.present = present;
            s.kind = Kind::Export; visit(s);
            s.kind = Kind::Size; visit(s);
        }
    }
    s = Spec{}; s.kind = Kind::Reset; visit(s);
    for (uint64_t offset = 0; offset < 128; ++offset) {
        s = Spec{}; s.kind = Kind::Address; s.address += offset; visit(s);
    }
    s.address = UINT64_MAX; s.frameBytes = UINT64_MAX; visit(s);
    for (uint32_t size : {0u,575u,576u,577u,831u,832u,833u,UINT32_MAX}) {
        for (uint64_t features : {uint64_t(3),uint64_t(7)}) {
            s = Spec{}; s.features = features; s.stateSize = size;
            s.advertised = features; s.present = features;
            s.kind = Kind::Metadata; visit(s);
            s.kind = Kind::Import; visit(s);
        }
    }
    for (uint32_t bytes : {0u,511u,512u,579u,580u,835u,836u}) {
        s = Spec{}; s.bytes = bytes; visit(s);
    }
    for (uint32_t byte = 0; byte < 48; ++byte) {
        s = Spec{}; s.reserved = byte; visit(s);
    }
    s = Spec{}; s.kind = Kind::Export; s.mxcsr = 0x10000; visit(s);
    s = Spec{}; s.kind = Kind::Export; s.features = 3; s.present = 0; s.mask = 0xffbf; visit(s);
    s = Spec{}; s.kind = Kind::Import; s.features = 3; s.advertised = 3; s.present = 3;
    s.stateSize = 576; s.extendedSize = s.bytes = 580; visit(s);
    SplitMix64 rng(Seed);
    for (uint64_t i = 0; i < GoldenRandomCases; ++i) {
        s = RandomFrame(rng,i); visit(s);
        if (i % 8 == 0) { s.kind = Kind::Export; visit(s); }
    }
}

template<class Visit>
void ForEachLive(uint64_t count,Visit visit) {
    SplitMix64 rng(LiveSeed);
    for (uint64_t i = 0; i < count; ++i) visit(RandomFrame(rng,i));
}
} // namespace brook::signal_fp_corpus
