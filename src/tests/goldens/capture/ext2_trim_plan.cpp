// Capture program for the ext2 TRIM planning code that the Rust port replaces (task #48).
// golden-source: src/tests/rust_parity/reference/ext2_trim_plan.h
// golden-source: src/kernel/src/ahci_read_plan.h
// golden-source: src/tests/rust_parity/reference/ssd_trim_plan.h
// golden-source: src/tests/rust_parity/ext2_trim_plan/Ext2TrimPlanCorpus.h
// usage: capture <source-sha256-hex> <output.bin>
//
// The corpus (Ext2TrimPlanCorpus.h) is shared with the parity test: scan runs over mutated in-memory
// ext2 images with injected read and emit failures, single-group validation over mutated bitmaps,
// payload planning over random and wide range lists, request parsing, payload limits and command
// planning. Each record holds its inputs (or the seed that generates them) and what the code did:
// reads issued, ranges emitted, payload bytes submitted. The never-trim-allocated-blocks invariant is
// covered by the bitmap mutations: a flipped allocated bit must turn a result into Invalid, never into
// an emitted range over that block.
#include "GoldenWriter.h"
#include "Ext2TrimPlanCorpus.h"

using namespace brook::ext2_trim_parity;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachSpec([&](const Spec& spec) { writer.Add(RecordFor<CppImpl>(spec)); });
    writer.WriteTo(argv[2]);
    return 0;
}
