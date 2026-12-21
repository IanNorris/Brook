// golden-source: src/kernel/src/acpi_tables.h
#include "../../rust_parity/acpi_tables/AcpiTablesCorpus.h"
using namespace brook::acpi_tables_corpus;
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    brook::golden::GoldenWriter writer(argv[1],Seed);
    Fixtures([&](const Case& c){writer.Add(Run<Original>(c));});
    writer.WriteTo(argv[2]);
}
