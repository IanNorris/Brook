// golden-source: src/kernel/src/debug_job_wire.h
#include <cstdint>

#include "../../rust_parity/debug_job_wire/DebugJobWireCorpus.h"

using namespace brook::debug_job_corpus;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase([&](const Bytes& request) { writer.Add(Run(request)); });
    writer.WriteTo(argv[2]);
    return 0;
}
