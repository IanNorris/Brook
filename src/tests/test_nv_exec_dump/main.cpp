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
    Capture state;
    assert(!state.TakeCancel() && !state.TakeWrite(0, 100));
    assert(state.Arm(42, 7, 4, 4096) && state.Accepting());
    assert(state.pid == 42 && state.incarnation == 7 && state.target == 4 && state.capacity == 4096);
    assert(!state.Arm(42, 8, 4, 4096) && state.incarnation == 7);
    state.jobs = jobs;
    state.njobs = state.pending = 1;
    state.state = State::Capturing;
    const auto cookie = state.Cookie(0);
    state.Drain(1000);
    assert(!state.Accepting() && state.Lookup(cookie) == jobs);
    assert(!state.TakeWrite(1099, 100));
    assert(state.TakeWrite(1100, 100));
    assert(!state.TakeCancel() && !state.TakeWrite(1100, 100) && !state.Lookup(cookie));
    state.state = State::Done;
    assert(state.Arm(42, 8, 1, 4096) && !state.Lookup(cookie));
    assert(state.TakeCancel() && !state.TakeCancel());
    state.state = State::Cancelled;
    assert(state.Arm(42, 9, 1, 4096));
    state.Drain(5000);
    assert(state.TakeWrite(5000, 100)); // no outstanding jobs

    constexpr uint32_t bind = (5u << 29) | (3u << 16) | (0x3808u / 4);
    const uint32_t words[] = {(1u << 29) | (1u << 16) | 0x100, bind, bind, 0x21, 0, 0x2008};
    const Push split[] = {{0, 0, 16, 0, Captured, 0}, {0, 16, 8, 0, Captured, 0}};
    unsigned descriptors = 0;
    ScanDescriptorCalls(split, 2, reinterpret_cast<const uint8_t*>(words), [&](uint64_t va) {
        assert(va == 0x2008);
        ++descriptors;
        return true;
    });
    assert(descriptors == 1); // no match in the unrelated packet payload
    const Push unreadable[] = {split[0], {0, 0, 8, 0, Vram, 0}};
    ScanDescriptorCalls(unreadable, 2, reinterpret_cast<const uint8_t*>(words), [&](uint64_t) {
        assert(false);
        return false;
    });

    const Push record{0x0102030405060708, 0, 0x11223344, 0, Vram, 0};
    const auto* wire = reinterpret_cast<const uint8_t*>(&record);
    assert(wire[0] == 8 && wire[7] == 1 && wire[16] == 0x44 && wire[19] == 0x11 && wire[24] == Vram);
}
