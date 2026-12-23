#include "Fixtures.h"
#include <cstdio>

namespace {

using namespace brook::acpi_s5;
using acpi_s5_fixtures::Append;
using acpi_s5_fixtures::Bytes;
using acpi_s5_fixtures::WithPackage;

AmlReader Reader(const Bytes& bytes)
{
    return {bytes.data(), static_cast<uint32_t>(bytes.size())};
}

void TestNamespaceNameTerm()
{
    const auto definition = WithPackage({'_', 'S', '5', '_', PackageOp}, {2, BytePrefix, 5, OneOp});
    auto aml = Reader(definition);
    S5State s5{};
    assert(NamespaceNameTerm(aml, {}, s5));
    assert(s5.found && s5.typeA == 5 && s5.typeB == 1 && !aml.Remaining());

    aml = Reader(definition);
    assert(!NamespaceNameTerm(aml, {}, s5));
    assert(s5.found && s5.typeA == 5 && s5.typeB == 1);
}

void TestNamespaceDeclaration()
{
    const Bytes alias = {'S', 'R', 'C', '0', 'D', 'S', 'T', '0'};
    RegionReferences references{};
    auto aml = Reader(alias);
    assert(NamespaceDeclaration(aml, {}, AliasOp, &references) && !aml.Remaining());

    const uint32_t destination = ('D' << 24) | ('S' << 16) | ('T' << 8) | '0';
    assert(references.Mention(destination));
    references.checking = true;
    aml = Reader(alias);
    assert(!NamespaceDeclaration(aml, {}, AliasOp, &references));

    const auto method = WithPackage({}, {'M', 'T', 'H', '0', 0, 0xa0});
    aml = Reader(method);
    assert(NamespaceDeclaration(aml, {}, MethodOp, nullptr) && !aml.Remaining());
}

void TestReadNamespaceContainer()
{
    const Bytes terms = {NoopOp};
    const auto processor = WithPackage({}, Append({'C','P','U','0', 0, 0, 0, 0, 0, 0}, terms));
    auto aml = Reader(processor);
    AmlReader body(nullptr, 0);
    AmlPath name{};
    assert(ReadNamespaceContainer(aml, {}, ProcessorOp, body, name));
    assert(!aml.Remaining() && name.minDepth == 1 && name.maxDepth == 1);
    assert(body.Remaining() == 1 && body.Peek() == NoopOp);

    const auto shortPowerResource = WithPackage({}, {'P', 'W', 'R', '0', 0, 0});
    aml = Reader(shortPowerResource);
    assert(!ReadNamespaceContainer(aml, {}, PowerResourceOp, body, name));
}

void TestNamespaceFieldTerm()
{
    const auto bankField = WithPackage({}, {'R', 'E', 'G', '0', 'B', 'N', 'K', '0',
                                             OneOp, 0, 'F', 'L', 'D', '0', 8});
    auto aml = Reader(bankField);
    RegionReferences references{};
    const uint32_t field = ('F' << 24) | ('L' << 16) | ('D' << 8) | '0';
    assert(references.Mention(field));
    references.checking = true;
    assert(NamespaceFieldTerm(aml, {}, BankFieldOp, &references));
    assert(!aml.Remaining() && references.AllFields());

    const auto shortIndexField = WithPackage({}, {'R', 'E', 'G', '0'});
    aml = Reader(shortIndexField);
    assert(!NamespaceFieldTerm(aml, {}, IndexFieldOp, nullptr));
}

void TestNamespaceExtendedTerm()
{
    const Bytes mutex = {'M', 'T', 'X', '0', 0};
    auto aml = Reader(mutex);
    assert(NamespaceExtendedTerm(aml, {}, MutexOp, nullptr) && !aml.Remaining());

    const Bytes event = {'E', 'V', 'T', '0'};
    aml = Reader(event);
    assert(NamespaceExtendedTerm(aml, {}, EventOp, nullptr) && !aml.Remaining());
    const Bytes truncatedMutex = {'M', 'T', 'X', '0'};
    aml = Reader(truncatedMutex);
    assert(!NamespaceExtendedTerm(aml, {}, MutexOp, nullptr));
}

void TestNamespaceDepthLimit()
{
    const Bytes s5 = {NameOp, RootChar, '_', 'S', '5', '_', PackageOp, 4, 2, ZeroOp, OneOp};
    const Bytes regionPrefix = {ExtOpPrefix, OperationRegionOp, 'R', 'E', 'G', '0', 0};
    const auto regionAtDepth = [&](unsigned adds) {
        Bytes operand = {ZeroOp};
        for (unsigned i = 0; i < adds; ++i)
            operand = Append({AddOp}, Append(operand, {ZeroOp, NullName}));
        return Append(Append(regionPrefix, operand), {OneOp});
    };
    const auto nest = [](Bytes terms, unsigned depth) {
        for (unsigned i = 0; i < depth; ++i)
            terms = WithPackage({ExtOpPrefix, DeviceOp}, Append({'D', 'E', 'V', '0'}, terms));
        return terms;
    };

    uint8_t a = 0xee, b = 0xff;
    bool references = false;
    uint32_t offset = 0;
    const auto read = [&](const Bytes& aml) {
        return brook::AcpiReadStaticS5(aml.data(), aml.size(), a, b, &offset, &references);
    };
    assert(read(nest(Append(regionAtDepth(8), s5), 24)) == brook::AcpiS5Result::Found);
    assert(a == 0 && b == 1 && !references);

    const auto tooDeepRegion = regionAtDepth(9);
    const auto tooDeepOperand = nest(Append(tooDeepRegion, s5), 24);
    assert(read(tooDeepOperand) == brook::AcpiS5Result::Unsupported);
    assert(offset == tooDeepOperand.size() - tooDeepRegion.size() - s5.size());

    const auto deepestDevice = nest(s5, 1);
    const auto tooDeepNamespace = nest(s5, 25);
    assert(read(tooDeepNamespace) == brook::AcpiS5Result::Unsupported);
    assert(offset == tooDeepNamespace.size() - deepestDevice.size());
}

// The limit is the facade's: the largest table is read, one byte more is refused unread.
void TestTableSizeLimit()
{
    constexpr size_t MaximumTableBytes = 1024 * 1024;
    uint8_t a = 0xee, b = 0xff;
    const Bytes largest(MaximumTableBytes, 0xa3), tooLarge(MaximumTableBytes + 1, 0xa3); // Noop
    assert(brook::AcpiReadStaticS5(largest.data(), largest.size(), a, b) == brook::AcpiS5Result::Absent);
    assert(brook::AcpiReadStaticS5(tooLarge.data(), tooLarge.size(), a, b) == brook::AcpiS5Result::Unsupported);
    assert(a == 0xee && b == 0xff);
}

} // namespace

int main()
{
    acpi_s5_fixtures::RunAcpiS5Fixtures(brook::AcpiReadStaticS5);
    TestNamespaceNameTerm();
    TestNamespaceDeclaration();
    TestReadNamespaceContainer();
    TestNamespaceFieldTerm();
    TestNamespaceExtendedTerm();
    TestNamespaceDepthLimit();
    TestTableSizeLimit();
    std::puts("ACPI static _S5 AML tests passed");
}
