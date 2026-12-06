#pragma once

#include <stdint.h>

namespace brook {

enum class HidrawTraceOp : uint8_t {
    Open, Close, Read, Write, Input, InputDropped, OutputComplete, Disconnect,
    PollReady, EpollReady, PollFallback, EpollFallback, PollRescanReady, EpollRescanReady, OutputDispatch
};

enum class HidrawObserve : uint8_t { None, Poll, Epoll };
enum class HidrawPacketKind : uint8_t { None, Initial, Continuation };

struct HidrawHeaderMetadata {
    uint32_t channel = 0;
    uint16_t length = 0;
    uint8_t code = 0;
    HidrawPacketKind kind = HidrawPacketKind::None;
};

inline HidrawHeaderMetadata HidrawTraceHeader(const uint8_t* frame, unsigned size) {
    if (!frame || size < 5) return {};
    const uint32_t channel = uint32_t(frame[0]) << 24 | uint32_t(frame[1]) << 16 |
                             uint32_t(frame[2]) << 8 | frame[3];
    if (!channel) return {};
    const uint8_t code = frame[4];
    if (!(code & 0x80)) {
        if (channel == 0xffffffff) return {};
        return {channel, 0, code, HidrawPacketKind::Continuation};
    }
    if (size < 7) return {};
    const uint16_t length = uint16_t(uint16_t(frame[5]) << 8 | frame[6]);
    if (length > 57 + 128 * 59) return {};
    return {channel, length, code, HidrawPacketKind::Initial};
}

struct HidrawTraceEvent {
    uint64_t sequence = 0, monoUs = 0, open = 0;
    uint32_t endpoint = 0, requested = 0, ready = 0;
    int32_t result = 0;
    uint16_t queued = 0, outQueued = 0;
    HidrawTraceOp op = HidrawTraceOp::Open;
    HidrawHeaderMetadata packet{};
};
constexpr unsigned HidrawTraceCapacity = 512, HidrawTraceBatch = 24;

struct HidrawTraceSnapshot {
    uint64_t capture = 0, total = 0, busyDrops = 0;
    bool enabled = false;
    unsigned count = 0;
    HidrawTraceEvent events[HidrawTraceBatch]{};
};

bool HidrawTraceSet(bool enabled);
bool HidrawTraceRead(uint64_t after, HidrawTraceSnapshot&);

} // namespace brook
