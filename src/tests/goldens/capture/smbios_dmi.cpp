// golden-source: src/kernel/src/platform/smbios_dmi.h
// golden-source: src/tests/rust_parity/smbios_dmi/SmbiosDmiCorpus.h
#include "../../rust_parity/smbios_dmi/SmbiosDmiCorpus.h"
using namespace brook::smbios_corpus;
int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    Edges([&](const Case& c) { writer.Add(Run<Cpp>(c)); });
    brook::golden::SplitMix64 random(CorpusSeed);
    for (unsigned i = 0; i < CaptureCases; ++i) writer.Add(Run<Cpp>(RandomTable(random)));
    writer.WriteTo(argv[2]);
}
