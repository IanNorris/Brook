// Parity for the large ext2 geometry helpers: the C++ original (large_ext2_geometry.h) against the
// Rust port through its facade (src/kernel/src/rust_facade/Ext2Geometry.h), and the facade against
// the golden captured from C++. Buffers are lent in their own allocations of exactly their size, so
// a facade that passes a wrong length changes the outcome instead of going unnoticed.
#include <cstdint>
#include <vector>

#include "LargeExt2GeometryCorpus.h"
#include "Parity.h"
#include "rust_facade/Ext2Geometry.h"

using namespace brook::large_ext2_geometry_parity;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

const uint8_t* DataOrNull(const Lent& lent) {
    return lent.present ? lent.bytes.data() : nullptr;
}

// The Rust port's answer, through the facade with the original signatures.
Outcome RustOutcome(const Case& input) {
    Outcome outcome;
    switch (input.helper) {
    case Helper::GeometryMake: {
        brook::LargeExt2Geometry geometry{};
        outcome.ok = brook::rust_facade::LargeExt2GeometryMake(input.blocks, geometry);
        outcome.geometry = geometry;
        break;
    }
    case Helper::HasBackup:
        outcome.ok = brook::rust_facade::LargeExt2HasBackup(input.group);
        break;
    case Helper::GroupBounds: {
        uint64_t first = 0, end = 0;
        outcome.ok = brook::rust_facade::LargeExt2GroupBounds(input.geometry, input.group, first, end);
        outcome.first = first;
        outcome.end = end;
        break;
    }
    case Helper::ClassifyHeader: {
        brook::LargeExt2Geometry geometry{};
        const auto state = brook::rust_facade::LargeExt2ClassifyHeader(
            DataOrNull(input.first), input.first.size, input.expectedBytes, DataOrNull(input.uuid), geometry);
        outcome.state = static_cast<uint8_t>(state);
        outcome.geometry = geometry;
        break;
    }
    case Helper::GroupDescriptorValid:
        outcome.ok = brook::rust_facade::LargeExt2GroupDescriptorValid(
            input.geometry, input.group, input.inodesPerGroup, DataOrNull(input.first), input.first.size);
        break;
    }
    return outcome;
}

void Compare(brook::parity::ParityRun& run) {
    ForEachEdgeCase([&](const Case& input) {
        CHECK_PARITY(run, InputsRecord(input), CaseRecord(input, CppOutcome(input)),
                     CaseRecord(input, RustOutcome(input)));
    });
    brook::golden::SplitMix64 random(CorpusSeed);
    ForEachRandomCase(random, brook::parity::CaseCount(), [&](const Case& input) {
        CHECK_PARITY(run, InputsRecord(input), CaseRecord(input, CppOutcome(input)),
                     CaseRecord(input, RustOutcome(input)));
    });
}

void ReadLent(brook::parity::RecordReader& reader, Lent& lent) {
    lent.present = reader.Bool();
    lent.size = reader.U32();
    lent.bytes.clear();
    if (!lent.present) return;
    for (uint32_t index = 0; index < lent.size; index++) lent.bytes.push_back(reader.U8());
}

brook::LargeExt2Geometry ReadGeometry(brook::parity::RecordReader& reader) {
    brook::LargeExt2Geometry geometry{};
    geometry.blocks = reader.U32();
    geometry.groups = reader.U32();
    geometry.descriptorBytes = reader.U32();
    geometry.descriptorBlocks = reader.U32();
    return geometry;
}

// Decodes one golden record's inputs in the order InputsRecord wrote them.
Case DecodeInputs(brook::parity::RecordReader& reader) {
    Case input;
    input.helper = static_cast<Helper>(reader.U8());
    switch (input.helper) {
    case Helper::GeometryMake:
        input.blocks = reader.U32();
        break;
    case Helper::HasBackup:
        input.group = reader.U32();
        break;
    case Helper::GroupBounds:
        input.geometry = ReadGeometry(reader);
        input.group = reader.U32();
        break;
    case Helper::ClassifyHeader:
        ReadLent(reader, input.first);
        input.expectedBytes = reader.U64();
        ReadLent(reader, input.uuid);
        break;
    case Helper::GroupDescriptorValid:
        input.geometry = ReadGeometry(reader);
        input.group = reader.U32();
        input.inodesPerGroup = reader.U32();
        ReadLent(reader, input.first);
        break;
    }
    return input;
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Case input = DecodeInputs(reader);
    return CaseRecord(input, RustOutcome(input));
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"large_ext2_geometry", Compare, Replay});
}
