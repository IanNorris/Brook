// golden-source: src/kernel/src/panic_journal.h
#include <cstdint>

#include "../../rust_parity/panic_journal_pure/PanicJournalPureCorpus.h"

using namespace brook::panic_journal_corpus;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase([&](const Case& c) { writer.Add(Run(c)); });
    writer.WriteTo(argv[2]);
    return 0;
}
