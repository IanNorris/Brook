#include "SignalFpCorpus.h"
#include "Parity.h"
#include "rust_facade/SignalFpState.h"

using namespace brook::signal_fp_corpus;
using brook::parity::Bytes;
using brook::SignalFpImage;

namespace {
struct RustImpl {
    static bool Import(SignalFpImage& out,const SignalFpImage& in,const Spec& s) {
        return brook::rust_facade::SignalFpImport(out,in,s.bytes,s.features,s.mask);
    }
    static bool Export(SignalFpImage& out,const SignalFpImage& in,const Spec& s) {
        return brook::rust_facade::SignalFpExport(out,in,s.features,s.mask);
    }
    static bool Metadata(const SignalFpImage& in,uint64_t features,size_t& size) {
        return brook::rust_facade::SignalFpExtendedMetadata(in,features,size);
    }
    static void Reset(SignalFpImage& out) {
        if (!brook::rust_facade::SignalFpReset(out)) brook::parity::Fail("reset refused exact-sized image");
    }
    static uint64_t Address(uint64_t base,size_t bytes) { return brook::rust_facade::SignalFpUserAddress(base,bytes); }
    static size_t Size(uint64_t features) { return brook::rust_facade::SignalFpStateSize(features); }
};

void Compare(brook::parity::ParityRun& run) {
    const auto compare = [&](const Spec& s) {
        CHECK_PARITY(run,Inputs(s),Run<CppImpl>(s),Run<RustImpl>(s));
    };
    ForEachGolden(compare);
    ForEachLive(brook::parity::CaseCount(),compare);
}

Record Replay(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    Spec s;
    const uint8_t kind = reader.U8();
    if (kind > uint8_t(Kind::Size)) brook::parity::Fail("unknown FP image operation");
    s.kind = Kind(kind);
    s.features = reader.U64();
    s.mask = reader.U32();
    s.mxcsr = reader.U32();
    s.advertised = reader.U64();
    s.present = reader.U64();
    s.compacted = reader.U64();
    s.magic = reader.U32();
    s.trailer = reader.U32();
    s.stateSize = reader.U32();
    s.extendedSize = reader.U32();
    s.bytes = reader.U32();
    s.reserved = reader.U32();
    s.pattern = reader.U8();
    s.address = reader.U64();
    s.frameBytes = reader.U64();
    return Run<RustImpl>(s);
}
} // namespace

int main(int argc,char** argv) {
    return brook::parity::Main(argc,argv,{"signal_fp_state",Compare,Replay});
}
