#pragma once
// One reading of the RTX's graphics clock, as the GSP firmware reports it: the value, why it is
// missing when it is, and the text the bridge and /proc/brook_gpu print. How it is asked for is in
// nv_gsp/nv_gpu_clock_read.h. No kernel dependencies (host test: src/tests/test_nv_gpu_clock).
//
// Two different clocks, and they do not have to agree:
//   requested  what the firmware's own clock control is asking for (nvidia-smi shows this one)
//   measured   what the firmware counted. On our idle card the request was 300 MHz and the
//              measurement 181 MHz, so a difference is information, not an error.
#include <stdint.h>

namespace brook::nvclockread {

// Zero is "not read": kernel globals and copied samples start as zeroed memory.
enum class ReadingState : uint8_t {
    NotRead = 0,
    Available,
    RmNotRunning,
    ShuttingDown,
    Stale,
    UnsupportedGpu,
    UnsupportedFirmware,
    ChannelBusy,
    PreviousUnanswered,
    SendFailed,
    NoReply,
    RpcError,
    ControlError,
    WrongLength,
    WrongEcho,
    OutOfRange,
    RequestsDisagree,
};

inline const char* ReadingStateText(ReadingState state) {
    switch (state) {
    case ReadingState::NotRead: return "not read recently";
    case ReadingState::Available: return "available";
    case ReadingState::RmNotRunning: return "GSP firmware is not running";
    case ReadingState::ShuttingDown: return "GSP firmware is being shut down";
    case ReadingState::Stale: return "stale";
    case ReadingState::UnsupportedGpu: return "layout not known for this GPU";
    case ReadingState::UnsupportedFirmware: return "layout not known for this firmware version";
    case ReadingState::ChannelBusy: return "display or game held the firmware channel";
    case ReadingState::PreviousUnanswered: return "previous query still unanswered";
    case ReadingState::SendFailed: return "query could not be sent";
    case ReadingState::NoReply: return "no reply in time";
    case ReadingState::RpcError: return "message rejected by the firmware";
    case ReadingState::ControlError: return "query refused by the firmware";
    case ReadingState::WrongLength: return "reply has an unexpected length";
    case ReadingState::WrongEcho: return "reply does not match the query";
    case ReadingState::OutOfRange: return "reply has an impossible clock";
    case ReadingState::RequestsDisagree: return "reply has two different requested clocks";
    }
    return "unknown";
}

struct Reading {
    ReadingState state = ReadingState::NotRead;
    uint32_t requestedKilohertz = 0;   // both clocks are 0 unless state is Available
    uint32_t measuredKilohertz = 0;
    uint32_t firmwareStatus = 0;       // the firmware's own error code for RpcError and ControlError
    uint64_t atMilliseconds = 0;       // kernel clock when the attempt finished

    bool Available() const { return state == ReadingState::Available; }
};

// A clock changes in milliseconds, so an older reading is not "the clock now". Three sampler periods.
constexpr uint64_t kFreshMilliseconds = 3000;
// Two CPUs' clocks may disagree by a tick, so a reading from just ahead of `now` has age 0.
inline uint64_t ReadingAge(const Reading& reading, uint64_t nowMilliseconds) {
    return nowMilliseconds > reading.atMilliseconds ? nowMilliseconds - reading.atMilliseconds : 0;
}
// What a reading is worth at `now`: itself while fresh, afterwards a reason and no number.
inline Reading ReadingAt(const Reading& reading, uint64_t nowMilliseconds) {
    if (ReadingAge(reading, nowMilliseconds) <= kFreshMilliseconds) return reading;
    Reading old;
    old.state = reading.Available() ? ReadingState::Stale : ReadingState::NotRead;
    old.atMilliseconds = reading.atMilliseconds;
    return old;
}

constexpr uint32_t kKilohertzPerMegahertz = 1000;
inline uint32_t RoundedMegahertz(uint32_t kilohertz) {
    return (kilohertz + kKilohertzPerMegahertz / 2) / kKilohertzPerMegahertz;
}

} // namespace brook::nvclockread
