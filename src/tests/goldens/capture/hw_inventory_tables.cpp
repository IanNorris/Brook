// golden-source: src/kernel/src/hw_inventory_format.h
#include <cstdint>

#include "../../rust_parity/hw_inventory_tables/HwInventoryTablesCorpus.h"

using namespace brook::hw_tables_corpus;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase([&](const Case& c) { writer.Add(Run(c)); });
    writer.WriteTo(argv[2]);
    return 0;
}
