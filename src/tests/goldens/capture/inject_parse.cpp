// golden-source: src/kernel/src/inject_parse.h
#include <cstdint>

#include "../../rust_parity/inject_parse/InjectParseCorpus.h"

using namespace brook::inject_corpus;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase([&](const Case& c) { writer.Add(Run(c)); });
    writer.WriteTo(argv[2]);
    return 0;
}
