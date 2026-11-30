#pragma once
#include <stdint.h>

namespace brook::nvexec {
constexpr uint32_t MaxJobs = 256, MaxPushes = MaxJobs * 512;
constexpr uint32_t MaxPushBytes = 16u << 20, MaxWordsBytes = 64u << 20;
constexpr uint32_t MaxMaps = 131072, MaxObjects = MaxJobs * 8, MaxDescriptors = 16384;
enum Reason : uint32_t { Captured, Unmapped, Vram, InvalidLength, Budget, Unreadable };
enum Domain : uint32_t { NoBacking, Gart, Video };

// BROOKEXEC1 binary sections. Fields are unsigned little-endian, on-disk
// offsets are in bytes, and words_offset is relative to the words section.
struct Job {
    uint64_t file, queued_us, submitted_us, completed_us;
    uint32_t pid, channel, slot, sequence, first_push, push_count, waits, signals;
};
struct Push { uint64_t va, words_offset; uint32_t bytes, flags, reason, reserved; };
struct Map {
    uint64_t file, va, bytes, bo_size, bo_offset;
    uint32_t bo, domain, kind, flags; // bit 0 sparse, bit 1 split
};
struct Descriptor { uint64_t va, value; uint32_t job, reason; };
struct Object { uint64_t file; uint32_t channel, handle, cls, reserved; };
static_assert(sizeof(Job) == 64 && sizeof(Push) == 32 && sizeof(Map) == 56 && sizeof(Object) == 24 &&
              sizeof(Descriptor) == 24);

template <class Mapping>
const Mapping* Find(const Mapping* maps, uint32_t count, uint64_t va) {
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (maps[mid].va <= va) lo = mid + 1;
        else hi = mid;
    }
    while (lo) {
        const auto& candidate = maps[--lo];
        if (candidate.sparse) continue;
        // Backed intervals cannot overlap each other.
        return va - candidate.va < candidate.range ? &candidate : nullptr;
    }
    return nullptr;
}

struct Span { uint64_t size; uint32_t reason; };
template <class Mapping, class Read>
Reason CopyPush(const Mapping* maps, uint32_t count, uint64_t va, uint32_t bytes,
                uint8_t* output, Read read) {
    if (!bytes || (bytes & 3) || bytes > MaxPushBytes || va > (~uint64_t{0}) - bytes)
        return InvalidLength;
    const uint64_t end = va + bytes;
    for (uint64_t at = va; at < end;) {
        const auto* mapping = Find(maps, count, at);
        if (!mapping) return Unmapped;
        const uint64_t delta = at - mapping->va;
        const uint64_t available = mapping->range - delta;
        const uint64_t take = end - at < available ? end - at : available;
        const auto span = read(*mapping, delta, take, output ? output + (at - va) : nullptr);
        if (span.reason != Captured) return static_cast<Reason>(span.reason);
        if (span.size != take) return Unreadable;
        at += take;
    }
    return Captured;
}

// The NVK headers fix 3D at subchannel 0 (nv_push.h:68–97) and
// BIND_CBUF_DESC at macro index 1 (nvk_mme.h:17, clc597.h:4684).
// Walk framing, skipping packet payloads except that macro's three dwords.
template <class DescriptorVisit>
void ScanDescriptorCalls(const Push* pushes, uint32_t count, const uint8_t* words,
                         DescriptorVisit visit) {
    constexpr uint32_t BindCbufHeader = (5u << 29) | (3u << 16) | (0x3808u / 4);
    uint32_t remaining = 0, vaHigh = 0;
    bool bind = false;
    for (uint32_t index = 0; index < count; ++index) {
        const auto& push = pushes[index];
        if (push.reason != Captured) {
            if ((push.bytes & 3) || push.bytes / 4 > remaining) return;
            remaining -= push.bytes / 4;
            bind = false;
            continue;
        }
        const auto* data = words + push.words_offset;
        uint32_t available = push.bytes / 4;
        while (available) {
            if (remaining && !bind) {
                const uint32_t skip = remaining < available ? remaining : available;
                data += skip * sizeof(uint32_t);
                available -= skip;
                remaining -= skip;
                continue;
            }
            uint32_t value;
            __builtin_memcpy(&value, data, sizeof(value));
            data += sizeof(value);
            --available;
            if (remaining) {
                if (remaining == 2) vaHigh = value;
                if (--remaining == 0 && !visit((uint64_t(vaHigh) << 32) | value)) return;
                continue;
            }
            if (!value) continue;
            const uint32_t opcode = value >> 29;
            if (opcode == 7) break;
            if (opcode == 4) continue;
            if (opcode != 1 && opcode != 3 && opcode != 5) return;
            remaining = (value >> 16) & 0x1fff;
            bind = value == BindCbufHeader;
        }
    }
}

enum class State : uint8_t { Idle, Armed, Capturing, Draining, Writing, Done, Failed, Cancelled };
struct Capture {
    State state = State::Idle;
    uint64_t generation = 0, incarnation = 0, drain_us = 0, end_file = 0;
    uint32_t pid = 0, target = 0, bytes = 0, capacity = 0, pending = 0;
    uint32_t njobs = 0, npushes = 0, nstart = 0, nend = 0, nobjects = 0;
    uint32_t ndescriptors = 0;
    bool truncated = false, maps_truncated = false, descriptors_truncated = false;
    int write_result = 0;
    Job* jobs = nullptr;
    Push* pushes = nullptr;
    uint8_t* words = nullptr;
    Map* start = nullptr;
    Map* end = nullptr;
    Object* objects = nullptr;
    Descriptor* descriptors = nullptr;
    bool Busy() const {
        return state == State::Armed || state == State::Capturing ||
               state == State::Draining || state == State::Writing;
    }
    bool Accepting() const { return state == State::Armed || state == State::Capturing; }
    bool Arm(uint32_t newPid, uint64_t newIncarnation, uint32_t maxJobs, uint32_t maxBytes) {
        if (Busy() || generation >= (~uint64_t{0} >> 16)) return false;
        const uint64_t next = generation + 1;
        *this = {};
        generation = next;
        pid = newPid;
        incarnation = newIncarnation;
        target = maxJobs;
        capacity = maxBytes;
        state = State::Armed;
        return true;
    }
    void Drain(uint64_t now) {
        state = State::Draining;
        drain_us = now;
    }
    bool TakeWrite(uint64_t now, uint64_t timeout) {
        if (state != State::Draining || (pending && now - drain_us < timeout)) return false;
        state = State::Writing;
        return true;
    }
    bool TakeCancel() {
        if (!Busy() || state == State::Writing) return false;
        state = State::Writing;
        return true;
    }
    uint64_t Cookie(uint32_t index) const { return (generation << 16) | (index + 1); }
    Job* Lookup(uint64_t cookie) {
        const uint32_t index = cookie & 0xffffu;
        if (!index || index > njobs || cookie >> 16 != generation ||
            (state != State::Capturing && state != State::Draining)) return nullptr;
        return &jobs[index - 1];
    }
    bool Reserve(uint32_t size) const { return size <= capacity - bytes; }
};
}
