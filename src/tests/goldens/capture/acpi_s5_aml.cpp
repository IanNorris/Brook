// golden-source: src/kernel/src/acpi_s5_aml.h
#include <cstdint>
#include "GoldenWriter.h"
#include "../../test_acpi_s5_aml/Fixtures.h"

namespace {
constexpr uint64_t CorpusSeed = 0x616370695f733521ULL; // "acpi_s5!"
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

    const Bytes s5 = WithPackage({0x08, 0x5c, '_', 'S', '5', '_', 0x12}, {2, 0x0a, 5, 1});
    const Bytes region = {0x5b, 0x80, 'R', 'E', 'G', '0', 0, 0, 1};
    const Bytes field = WithPackage({0x5b, 0x81},
                                    {'R', 'E', 'G', '0', 0, 0, 8, 1, 0, 0,
                                     2, 'P', 'I', 'N', '0', 2, 0x11, 2, 0,
                                     3, 0, 0, 0, 'F', 'L', 'D', '0', 8});
    const Bytes indexField = WithPackage({0x5b, 0x86},
                                         {'R', 'E', 'G', '0', 'I', 'D', 'X', '0', 0});
    const Bytes bankField = WithPackage({0x5b, 0x87},
                                        {'R', 'E', 'G', '0', 'B', 'N', 'K', '0', 1, 0});
    const Bytes declarations = {0x5b, 1, 'M', 'T', 'X', '0', 0,
                                0x5b, 2, 'E', 'V', 'T', '0',
                                0x15, 'E', 'X', 'T', '0', 0, 0,
                                0x06, 0x2e, 'D', 'E', 'V', '0', 'N', 'A', 'M', '0',
                                      0x2f, 1, 'A', 'L', 'S', '0'};
    const Bytes nested = WithPackage({0x5b, 0x85}, Append({'T', 'H', 'M', '0'}, s5));
    const Bytes power = WithPackage({0x5b, 0x84}, Append({'P', 'W', 'R', '0', 0, 0, 0}, nested));
    const Bytes cpu = WithPackage({0x5b, 0x83}, Append({'C', 'P', 'U', '0', 0, 0, 0, 0, 0, 0}, power));
    const Bytes table = Append(Append(Append(region, field), Append(indexField, bankField)),
                               Append(declarations, Append({0xa3}, cpu)));
    const auto observe = [&](const uint8_t* data, uint32_t length) {
        uint8_t a = 0xa5, b = 0x5a;
        bool references = true;
        capture(data, length, a, b, nullptr, &references);
        a = 0xa5;
        b = 0x5a;
        capture(data, length, a, b);
    };
    observe(nullptr, 0);
    for (uint32_t length = 0; length <= table.size(); ++length) observe(table.data(), length);

    brook::golden::SplitMix64 random(CorpusSeed);
    constexpr unsigned MutatedCases = 128;
    for (unsigned i = 0; i < MutatedCases; ++i) {
        Bytes mutated = table;
        const auto position = random.NextBelow(mutated.size());
        mutated[position] ^= uint8_t(1u << random.NextBelow(8));
        observe(mutated.data(), static_cast<uint32_t>(mutated.size()));
    }
    writer.WriteTo(argv[2]);
}
