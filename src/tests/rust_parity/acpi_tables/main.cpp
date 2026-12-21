#include "AcpiTablesCorpus.h"
#include "Parity.h"
#include "rust_facade/AcpiTables.h"

namespace brook::acpi_tables_corpus {
struct Facade {
    using Reader=rust_facade::AcpiTableReader;
    static bool Normalize(uint8_t* data,uint32_t size){return rust_facade::AcpiDellNormalizeMadt(data,size);}
    static bool Available(AcpiS5Info value){return rust_facade::AcpiS5Available(value);}
};

void CheckBoundary() {
    uint8_t scratch[256]{};
    auto step=brook_rust_firmware_acpi_tables_begin_initialize(Rsdp);
    assert(step.read==1 && step.physical==Rsdp && step.length==20);
    auto refuse=[&](BrookRustAcpiReaderCursor cursor,uint32_t length) {
        auto result=brook_rust_firmware_acpi_tables_advance(cursor,1,{scratch,length});
        assert(!result.read && !result.succeeded);
    };
    auto forged=step.cursor;
    forged.phase=0xffffffffu;refuse(forged,20);
    forged=step.cursor;forged.address=0;refuse(forged,20);
    forged=step.cursor;forged.remaining=0xffffffffu;refuse(forged,20);
    forged=step.cursor;forged.state.count=0xffffffffu;refuse(forged,20);
    forged=step.cursor;forged.operation=0xffffffffu;refuse(forged,20);
    refuse(step.cursor,19);
    refuse(step.cursor,21);
    auto bad=brook_rust_firmware_acpi_tables_begin_lookup(
        {Xsdt,0xffffffffu,8},BrookRustAcpiReaderOperation_Find,0,0);
    assert(!bad.read && !bad.succeeded);
    bad=brook_rust_firmware_acpi_tables_begin_checksum(Fadt,AcpiTableReader::MaximumTableBytes+1);
    assert(!bad.read && !bad.succeeded);
    auto fadt=brook_rust_firmware_acpi_tables_begin_fadt(BrookRustAcpiFadtOperation_Sleep,Fadt,276,6);
    assert(fadt.read==1 && fadt.length==4);
    auto refuseFadt=[&](BrookRustAcpiFadtCursor cursor,uint32_t length) {
        auto result=brook_rust_firmware_acpi_tables_advance_fadt(cursor,1,{scratch,length});
        assert(!result.read && !result.outcome.address && !result.outcome.pm1a);
    };
    auto corrupt=fadt.cursor;corrupt.phase=0xffffffffu;refuseFadt(corrupt,4);
    corrupt=fadt.cursor;corrupt.length=0xffffffffu;refuseFadt(corrupt,4);
    corrupt=fadt.cursor;corrupt.operation=0xffffffffu;refuseFadt(corrupt,4);
    corrupt=fadt.cursor;corrupt.legacy_a=0x404;refuseFadt(corrupt,4);
    refuseFadt(fadt.cursor,3);
    assert(!brook_rust_firmware_acpi_tables_begin_fadt(0xffffffffu,Fadt,276,6).read);
}
void Compare(parity::ParityRun& run) {
    CheckBoundary();
    auto compare=[&](const Case& c){CHECK_PARITY(run,Inputs(c),Run<Original>(c),Run<Facade>(c));};
    Fixtures(compare);
    golden::SplitMix64 random(Seed);
    const auto count=parity::CaseCount();
    for(uint64_t i=0;i<count;++i) {
        Case c{static_cast<Operation>(random.NextBelow(OperationCount)),
               static_cast<Layout>(random.NextBelow(RootLimit))};
        c.index=random.NextBelow(5);
        c.offset=random.NextBelow(300);c.length=random.NextBelow(300);
        c.fault=random.NextBelow(20);
        c.shortRead=random.NextBelow(2)!=0;c.absent=random.NextBelow(16)==0;
        c.mutationRegion=random.NextBelow(6);
        c.xorByte=uint8_t(random.NextU32());
        c.mutationOffset=random.NextBelow(300);
        c.repairChecksum=random.NextBelow(2)!=0;
        compare(c);
    }
}
Record Replay(const parity::Bytes& bytes) {
    parity::RecordReader reader(bytes);
    Case c{static_cast<Operation>(reader.U8()),static_cast<Layout>(reader.U8()),
        reader.U32(),reader.U32(),reader.U32(),reader.U32(),reader.Bool(),reader.Bool(),
        reader.U8(),reader.U8(),reader.U32(),reader.Bool()};
    return Run<Facade>(c);
}
}
int main(int argc,char** argv) {
    using namespace brook::acpi_tables_corpus;
    return brook::parity::Main(argc,argv,{"acpi_tables",Compare,Replay});
}
