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

    // Gaps found in review of #13 (DataObject string and integer branches, and the
    // two-pass reference-table return). Appended after the original corpus so every
    // earlier record keeps its position; captured from the pre-split header.
    const auto name = [](char a, char b, char c, char d) { return Bytes{uint8_t(a), uint8_t(b), uint8_t(c), uint8_t(d)}; };
    const auto namedObject = [&](const Bytes& data) { return Append(Append({0x08}, name('O', 'B', 'J', '0')), data); };
    const Bytes stringData = {0x0d, 't', 'e', 'x', 't', 0};
    const Bytes emptyString = {0x0d, 0};
    const Bytes unterminatedString = {0x0d, 't', 'e', 'x', 't'};
    const Bytes zeroInteger = {0x00};
    const Bytes oneInteger = {0x01};
    const Bytes byteInteger = {0x0a, 5};
    const Bytes wordInteger = {0x0b, 0x34, 0x12};
    const Bytes dwordInteger = {0x0c, 0x78, 0x56, 0x34, 0x12};
    const Bytes qwordInteger = {0x0e, 1, 2, 3, 4, 5, 6, 7, 8};
    const Bytes notAnInteger = {0xff};
    const Bytes packageData = WithPackage({0x12}, {2, 0x0a, 1, 0x0a, 2});
    const Bytes variablePackageData = WithPackage({0x13}, {0x0a, 2, 0x0a, 1});
    const Bytes bufferData = WithPackage({0x11}, {0x0a, 2, 0xaa, 0xbb});
    const Bytes dataObjects[] = {stringData, emptyString, unterminatedString, zeroInteger, oneInteger, byteInteger,
                                 wordInteger, dwordInteger, qwordInteger, notAnInteger, packageData,
                                 variablePackageData, bufferData};
    Bytes dataTable;
    for (const auto& data : dataObjects) {
        const Bytes single = namedObject(data);
        observe(single.data(), static_cast<uint32_t>(single.size()));
        const Bytes withS5 = Append(single, s5);
        observe(withS5.data(), static_cast<uint32_t>(withS5.size()));
        // Every prefix, so a string or integer cut mid-operand is also recorded.
        for (uint32_t length = 0; length <= withS5.size(); ++length) observe(withS5.data(), length);
        if (data != unterminatedString && data != notAnInteger) dataTable = Append(dataTable, single);
    }
    const Bytes stringThenS5 = Append(dataTable, s5);
    observe(stringThenS5.data(), static_cast<uint32_t>(stringThenS5.size()));

    // Region operands named by NameSeg force the second pass: it must see each name as a
    // field and as no method, external or alias. These cover the full-table Found return.
    const auto referencedRegion = [&](const Bytes& first, const Bytes& second) {
        return Append(Append(Append({0x5b, 0x80}, name('R', 'E', 'G', '1')), Bytes{0}), Append(first, second));
    };
    const Bytes addressName = name('A', 'D', 'D', 'R'), lengthName = name('L', 'E', 'N', '0');
    const Bytes region1 = referencedRegion(addressName, lengthName);
    const Bytes bothFields = WithPackage({0x5b, 0x81}, Append(Append(name('R', 'E', 'G', '1'), {0}),
                                         Append(Append(addressName, {8}), Append(lengthName, {8}))));
    const Bytes oneField = WithPackage({0x5b, 0x81}, Append(Append(name('R', 'E', 'G', '1'), {0}),
                                       Append(addressName, {8})));
    const Bytes addressMethod = WithPackage({0x14}, Append(addressName, {0}));
    const Bytes addressExternal = Append({0x15}, Append(addressName, {0, 0}));
    const Bytes addressAlias = Append({0x06}, Append(name('S', 'R', 'C', '0'), addressName));
    const Bytes addOperand = Append({0x5b, 0x80}, Append(name('R', 'E', 'G', '2'),
                                    Append({0, 0x72}, Append(addressName, Append({0x0a, 4, 0}, {0x0a, 8})))));
    const Bytes referenceTables[] = {
        Append(Append(region1, bothFields), s5),               // Found, references used
        Append(region1, bothFields),                           // Absent, references used
        Append(Append(region1, oneField), s5),                 // second pass: a name is not a field
        Append(Append(Append(region1, bothFields), addressMethod), s5),
        Append(Append(Append(region1, bothFields), addressExternal), s5),
        Append(Append(Append(region1, bothFields), addressAlias), s5),
        Append(Append(addOperand, Append(WithPackage({0x5b, 0x81}, Append(Append(name('R', 'E', 'G', '2'), {0}),
                                                     Append(addressName, {8}))), {})), s5),
        Append(Append(bothFields, region1), s5),               // field before its region
    };
    for (const auto& table2 : referenceTables) {
        observe(table2.data(), static_cast<uint32_t>(table2.size()));
        for (uint32_t length = 0; length <= table2.size(); ++length) observe(table2.data(), length);
    }
    // More distinct region names than RegionReferences::Capacity (16) in one table.
    Bytes manyRegions = bothFields;
    for (unsigned i = 0; i < 18; ++i)
        manyRegions = Append(manyRegions, Append(Append({0x5b, 0x80}, name('R', 'G', char('A' + i), '0')),
                                                 Append({0}, Append(name('N', char('A' + i), 'M', '0'), {0}))));
    observe(manyRegions.data(), static_cast<uint32_t>(manyRegions.size()));

    constexpr unsigned MutatedDataCases = 128;
    for (unsigned i = 0; i < MutatedDataCases; ++i) {
        Bytes mutated = (i & 1) ? Append(referenceTables[0], {}) : stringThenS5;
        const auto position = random.NextBelow(mutated.size());
        mutated[position] ^= uint8_t(1u << random.NextBelow(8));
        observe(mutated.data(), static_cast<uint32_t>(mutated.size()));
    }

    // Follow-up to #74: references used, with a Method, an External and an Alias that do NOT name a
    // referenced region operand. RegionReferences::MayInvoke is false for them in the checking pass,
    // so _S5 is still Found and usedRegionReferences is set. Appended last so earlier records keep
    // their positions.
    const Bytes unrelatedMethod = WithPackage({0x14}, Append(name('M', 'T', 'H', '1'), {0}));
    const Bytes unrelatedExternal = Append({0x15}, Append(name('E', 'X', 'T', '1'), {0, 0}));
    const Bytes unrelatedAlias = Append({0x06}, Append(name('S', 'R', 'C', '1'), name('A', 'L', 'S', '1')));
    const Bytes unrelatedTable = Append(Append(Append(Append(region1, bothFields), unrelatedMethod),
                                               Append(unrelatedExternal, unrelatedAlias)), s5);
    observe(unrelatedTable.data(), static_cast<uint32_t>(unrelatedTable.size()));
    for (uint32_t length = 0; length <= unrelatedTable.size(); ++length) observe(unrelatedTable.data(), length);
    writer.WriteTo(argv[2]);
}
