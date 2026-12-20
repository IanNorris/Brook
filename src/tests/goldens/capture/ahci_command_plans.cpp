// golden-source: src/kernel/src/ahci_read_plan.h
// golden-source: src/kernel/src/ahci_write_plan.h
// golden-source: src/kernel/src/ahci_completion.h
#include <cstdint>

#include "../../rust_parity/ahci_command_plans/AhciCommandPlansCorpus.h"

using namespace brook::ahci_plans;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase(GoldenRandomCases, false, [&](const Case& c) { writer.Add(EncodeOutcome(c, RunCpp(c))); });
    writer.WriteTo(argv[2]);
    return 0;
}
