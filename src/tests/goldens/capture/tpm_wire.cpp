// golden-source: src/kernel/src/tpm_wire.h
// golden-source: src/kernel/src/tpm.h
#include <cstdint>

#include "../../rust_parity/tpm_wire/TpmWireCorpus.h"

using namespace brook::tpm_corpus;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase([&](const Case& c) { writer.Add(Run(c)); });
    writer.WriteTo(argv[2]);
    return 0;
}
