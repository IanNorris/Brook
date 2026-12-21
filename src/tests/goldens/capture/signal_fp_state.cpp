// golden-source: src/kernel/src/signal_fp_state.h
// golden-source: src/tests/rust_parity/signal_fp_state/SignalFpCorpus.h
#include "SignalFpCorpus.h"

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    using namespace brook::signal_fp_corpus;
    brook::golden::GoldenWriter writer(argv[1], Seed);
    ForEachGolden([&](const Spec& spec) { writer.Add(Run<CppImpl>(spec)); });
    writer.WriteTo(argv[2]);
    return 0;
}
