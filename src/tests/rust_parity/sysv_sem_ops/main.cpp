#include "SysvSemCorpus.h"
#include "Parity.h"
#include "rust_facade/SysvSemOps.h"

using namespace brook::sem_corpus;
using brook::parity::Bytes;

namespace {
struct RustImpl {
    static uint64_t Wake(uint64_t deadline, uint64_t now, uint64_t tick) {
        return brook::rust_facade::SysvSemWakeTick(deadline, now, tick);
    }
    static brook::SysvSemOpResult Preview(const uint16_t* values, unsigned count, const int32_t* undo,
        const brook::SysvSemOp* ops, unsigned operations, uint16_t* proposed, int32_t* proposedUndo) {
        return brook::rust_facade::SysvSemPreview(values, count, undo, ops, operations, proposed, proposedUndo);
    }
};
void Compare(brook::parity::ParityRun& run) {
    const auto compare = [&](const Spec& s) {
        CHECK_PARITY(run, Inputs(s), Run<CppImpl>(s), Run<RustImpl>(s));
    };
    ForEachGolden(compare);
    ForEachLive(brook::parity::CaseCount(), compare);
}

Record Replay(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    Spec s;
    const uint8_t kind = reader.U8();
    if (kind == uint8_t(Kind::Wake)) {
        s.kind = Kind::Wake;
        s.deadline = reader.U64();
        s.now = reader.U64();
        s.tick = reader.U64();
    } else if (kind == uint8_t(Kind::Preview)) {
        auto& p = s.preview;
        const uint8_t shape = reader.U8();
        if (shape > uint8_t(Shape::AliasUndo)) brook::parity::Fail("unknown semaphore transaction shape");
        p.shape = Shape(shape);
        const uint32_t count = reader.U32(), operations = reader.U32();
        if (count > MaximumCount || operations > MaximumCount)
            brook::parity::Fail("semaphore corpus count exceeds its bound");
        for (uint32_t i = 0; i < count; ++i) p.values.push_back(uint16_t(reader.U32()));
        for (uint32_t i = 0; i < count; ++i) p.undo.push_back(int32_t(reader.I64()));
        for (uint32_t i = 0; i < operations; ++i) {
            const uint16_t number = uint16_t(reader.U32());
            const int16_t delta = int16_t(reader.I64());
            const uint16_t flags = uint16_t(reader.U32());
            p.ops.push_back({number, delta, flags});
        }
    } else {
        brook::parity::Fail("unknown semaphore corpus operation");
    }
    return Run<RustImpl>(s);
}
} // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"sysv_sem_ops", Compare, Replay});
}
