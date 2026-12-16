// golden-source: src/kernel/src/acpi_s5_aml.h
#include <cstdint>
#include "GoldenWriter.h"
#include "../../rust_parity/acpi_s5_aml/AcpiS5Corpus.h"

namespace {
using brook::acpi_s5_corpus::CorpusSeed;
using namespace brook;
using namespace acpi_s5_fixtures;

AcpiS5Result CaptureStaticS5(golden::GoldenWriter& writer, const uint8_t* aml, uint32_t size, uint8_t& typeA, uint8_t& typeB,
                            uint32_t* failureOffset, bool* usedRegionReferences)
{
    uint32_t offset = 0;
    const uint8_t initialA = typeA, initialB = typeB;
    const auto result = AcpiReadStaticS5(aml, size, typeA, typeB, &offset, usedRegionReferences);
    if (failureOffset) *failureOffset = offset;

    golden::Record record;
    record.Bool(aml != nullptr).U32(size).Bool(usedRegionReferences != nullptr)
          .U8(initialA).U8(initialB);
    if (aml) {
        for (uint32_t i = 0; i < size; ++i) record.U8(aml[i]);
    }
    record.U8(uint8_t(result)).U8(typeA).U8(typeB).U32(offset)
          .Bool(usedRegionReferences && *usedRegionReferences);
    writer.Add(record);
    return result;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    const auto capture = [&](const uint8_t* aml, uint32_t size, uint8_t& a, uint8_t& b,
                             uint32_t* offset = nullptr, bool* references = nullptr) {
        return CaptureStaticS5(writer, aml, size, a, b, offset, references);
    };
    RunAcpiS5Fixtures(capture);

    const auto observe = [&](const uint8_t* data, uint32_t length) {
        uint8_t a = 0xa5, b = 0x5a;
        bool references = true;
        capture(data, length, a, b, nullptr, &references);
        a = 0xa5;
        b = 0x5a;
        capture(data, length, a, b);
    };
    brook::acpi_s5_corpus::ForEachObservation(observe, [](const Bytes&) {});
    writer.WriteTo(argv[2]);
}
