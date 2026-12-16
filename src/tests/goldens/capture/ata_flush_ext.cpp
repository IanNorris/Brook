// golden-source: src/kernel/src/ahci_write_plan.h
// golden-source: src/kernel/src/ata_identify.h
#include <cstdint>

#include "../../rust_parity/ata_flush_ext/AtaFlushExtCorpus.h"

using namespace brook::ata_flush_corpus;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase([&](const Case& c) { writer.Add(Run(c)); });
    writer.WriteTo(argv[2]);
    return 0;
}
