#include "nv_exec_dump.h"
#include <cassert>
#include <cstring>

using namespace brook::nvexec;

int main() {
    struct Mapping { uint64_t va, range; bool sparse; uint8_t value; };
    const Mapping maps[] = {{0x1000, 0x4000, true, 0}, {0x2000, 8, false, 0x11},
                            {0x2008, 8, false, 0x22}};
    assert(!Find(maps, 3, 0x1000));
    assert(Find(maps, 3, 0x200c) == &maps[2]);
    uint8_t out[12]{};
    auto read = [](const Mapping& map, uint64_t, uint64_t n, uint8_t* dst) -> Span {
        if (dst) std::memset(dst, map.value, n);
        return {n, Captured};
    };
    assert(CopyPush(maps, 3, 0x2004, 12, out, read) == Captured);
    assert(out[3] == 0x11 && out[4] == 0x22 && out[11] == 0x22);
    assert(CopyPush(maps, 3, 0x2004, 16, nullptr, read) == Unmapped);
    assert(CopyPush(maps, 3, 0x2004, 7, out, read) == InvalidLength);
    assert(CopyPush(maps, 3, ~uint64_t{3}, 8, out, read) == InvalidLength);
    Capture capture;
    capture.capacity = 16;
    capture.bytes = 8;
    assert(capture.Reserve(8) && !capture.Reserve(12));
    Job jobs[1]{};
    capture.generation = 10;
    capture.jobs = jobs;
    capture.njobs = 1;
    capture.state = State::Draining;
    assert(capture.Lookup(capture.Cookie(0)) == jobs);
    ++capture.generation;
    assert(!capture.Lookup((10u << 16) | 1));
    const Push record{0x0102030405060708, 0, 0x11223344, 0, Vram, 0};
    const auto* wire = reinterpret_cast<const uint8_t*>(&record);
    assert(wire[0] == 8 && wire[7] == 1 && wire[16] == 0x44 && wire[19] == 0x11 && wire[24] == Vram);
}
