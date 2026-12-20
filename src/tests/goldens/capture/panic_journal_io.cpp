// golden-source: src/kernel/src/panic_journal.h
#include "../../rust_parity/panic_journal_io/PanicJournalIoCorpus.h"

using namespace brook::journal_io;
int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], Seed);
    Fixtures([&](const Case& c) { writer.Add(Run<Original>(c)); });
    writer.WriteTo(argv[2]);
}
