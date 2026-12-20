// Parity for strict GPT validation: the C++ original (strict_gpt_inventory.h, which the bootloader
// also includes) against its Rust twin through the facade
// (src/kernel/src/rust_facade/StrictGptInventory.h), and the facade against the golden captured
// from the C++. A twin parity test is permanent (docs/brook/rust-port.md, the twin rule): the C++
// stays until the M3 loader promotion, so this keeps Compare as well as Replay.
//
// Every call gets its own heap copy of each buffer with a guard byte after the lent length, so a
// facade that lends one byte too many or too few changes the result instead of going unnoticed.
#include <cstdint>

#include "Parity.h"
#include "StrictGptCorpus.h"
#include "rust_facade/StrictGptInventory.h"

using namespace brook::gpt_corpus;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

// The same four calls through the Rust facade.
struct FacadeImplementation {
    static uint32_t Crc32(const uint8_t* data, uint32_t length, bool header) {
        return brook::rust_facade::StrictCrc32(data, length, header);
    }
    static brook::StrictMbrResult ProtectiveMbr(const uint8_t* mbr, uint64_t sectors) {
        return brook::rust_facade::StrictGptProtectiveMbr(mbr, sectors);
    }
    static brook::StrictGptResult CheckHeader(const uint8_t* header, uint32_t sectorSize, uint64_t sectors, bool backup,
                                              brook::StrictGptHeader& out) {
        return brook::rust_facade::StrictGptCheckHeader(header, sectorSize, sectors, backup, out);
    }
    static brook::StrictGptResult CheckCopies(const brook::StrictGptHeader& a, const uint8_t* ae,
                                              const brook::StrictGptHeader& b, const uint8_t* be, uint32_t bytes) {
        return brook::rust_facade::StrictGptCheckCopies(a, ae, b, be, bytes);
    }
};

void Compare(brook::parity::ParityRun& run) {
    ForEachCase(brook::parity::CaseCount(), [&](const Case& c) {
        CHECK_PARITY(run, InputsRecord(Normalized(c)), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    });
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Case c = DecodeCase(reader);
    return RunWith<FacadeImplementation>(c, true);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"strict_gpt_inventory", Compare, Replay});
}
