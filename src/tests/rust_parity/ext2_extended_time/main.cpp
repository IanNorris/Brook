// Golden replay for ext2 extended timestamps. The C++ implementation was deleted at the cutover
// (task #33), so there is no compare mode: each record of goldens/rust/ext2_extended_time.bin,
// captured from the C++ before it went, is replayed through the C++ facade
// (src/kernel/src/rust_facade/Ext2ExtendedTime.h) into Rust, and must come back byte for byte.
#include <cstdint>

#include "Parity.h"
#include "ext2_extended_time.h"

using brook::parity::Bytes;
using brook::parity::Record;

namespace {

// Record layout of the golden (fields little-endian, as golden::Record writes them):
//   decode: kind 0, base u32, extra u32, succeeded u8, seconds i64, nanoseconds u32
//           (time fields zero after a failure; the C++ left its out-parameter alone)
//   encode: kind 1, seconds i64, nanoseconds u32, succeeded u8, base u32, extra u32
//           (sentinel fields after a failure)
constexpr uint8_t KindDecode = 0;
constexpr uint8_t KindEncode = 1;
// Every out-parameter is pre-set to a sentinel; a failed call must leave it as it was.
constexpr uint32_t BaseSentinel = 0xdeadbeefu;
constexpr uint32_t ExtraSentinel = 0xcafef00du;
constexpr int64_t SecondsSentinel = 0x5a5a5a5a5a5a5a5aLL;
constexpr uint32_t NanosecondsSentinel = 0xa5a5a5a5u;

// Appended to a replayed record when a failed call wrote an out-parameter. The golden never has
// it, so the replay fails on that case and shows its bytes.
constexpr uint8_t WrittenOnFailureMarker = 0xee;

Record ReplayDecode(uint32_t base, uint32_t extra) {
    brook::Ext2ExtendedTime time{SecondsSentinel, NanosecondsSentinel};
    const bool succeeded = brook::Ext2ExtendedTimeDecode(base, extra, time);
    Record record = Record()
                        .U8(KindDecode)
                        .U32(base)
                        .U32(extra)
                        .Bool(succeeded)
                        .I64(succeeded ? time.seconds : 0)
                        .U32(succeeded ? time.nanoseconds : 0);
    const bool untouched = time.seconds == SecondsSentinel && time.nanoseconds == NanosecondsSentinel;
    if (!succeeded && !untouched) record.U8(WrittenOnFailureMarker);
    return record;
}

// The golden records the encode outputs after the call, sentinels included, so an output written
// on failure already differs from it.
Record ReplayEncode(int64_t seconds, uint32_t nanoseconds) {
    uint32_t base = BaseSentinel;
    uint32_t extra = ExtraSentinel;
    const bool succeeded = brook::Ext2ExtendedTimeEncode({seconds, nanoseconds}, base, extra);
    return Record().U8(KindEncode).I64(seconds).U32(nanoseconds).Bool(succeeded).U32(base).U32(extra);
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const uint8_t kind = reader.U8();
    if (kind == KindDecode) {
        const uint32_t base = reader.U32();
        const uint32_t extra = reader.U32();
        return ReplayDecode(base, extra);
    }
    if (kind != KindEncode) brook::parity::Fail("unknown record kind in the ext2_extended_time golden");
    const int64_t seconds = reader.I64();
    const uint32_t nanoseconds = reader.U32();
    return ReplayEncode(seconds, nanoseconds);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ext2_extended_time", nullptr, Replay});
}
