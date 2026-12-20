// golden-source: src/kernel/src/strict_gpt_inventory.h
#include <cstdint>

#include "../../rust_parity/strict_gpt_inventory/StrictGptCorpus.h"

using namespace brook::gpt_corpus;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase(GoldenRandomCases, [&](const Case& c) { writer.Add(Run(c)); });
    writer.WriteTo(argv[2]);
    return 0;
}
