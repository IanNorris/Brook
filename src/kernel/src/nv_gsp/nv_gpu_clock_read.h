#pragma once
// Reads the RTX 2080's real graphics clock from the GSP firmware. Read-only.
//
// Where the layout comes from: we observed it on our own RTX 2080 running this same signed
// firmware (570.144), by recording what a clock query looks like on the wire on 22 Dec 2026. It is
// not taken from NVIDIA source, and the public headers do not describe this control. So the reply
// is believed only for that exact GPU and firmware and only when every field we understand looks
// as it did in the recording; anything else is "unavailable", never a guess.
//
// A control that SETS clocks also exists. It is deliberately not implemented or named here.
//
// Why the query is split into a send and a later collection: the firmware took 0.7 to 4.3 ms to
// answer in the recording, and the channel lock (nv-aux) is a spinlock that page flips and game
// submissions also need. The lock is therefore only tried, never waited for, held once to send and
// briefly for each look for the answer, and free while the firmware works.
//
// No kernel dependencies: the live code supplies a Port (host test: src/tests/test_nv_gpu_clock).
#include <stddef.h>
#include <stdint.h>
#include "../nv_gpu_clock.h"
#include "nv_gsp_queue.h"
#include "nvrm_r570_obj.h"

namespace brook::nvclockread {

// The only GPU and firmware the layout was observed on (names as in ChipOps).
constexpr const char kObservedGpu[] = "tu104";
constexpr const char kObservedFirmware[] = "570.144";

constexpr uint32_t kReadClockControl = 0x20809004u;   // sent to the subdevice object
constexpr uint32_t kParameterBytes = 1544;

// Byte offsets inside the parameters.
constexpr uint32_t kClockCountOffset = 4;             // how many clocks are asked for
constexpr uint32_t kClockDomainOffset = 12;           // which clock: one bit per clock
constexpr uint32_t kRequestedClockOffset = 16;        // kHz
constexpr uint32_t kRequestedClockCopyOffset = 20;    // kHz; equal to the one above in every recorded reply
constexpr uint32_t kMeasuredClockOffset = 28;         // kHz

constexpr uint32_t kOneClock = 1;
constexpr uint32_t kGraphicsClockDomain = 1;          // followed the locked graphics clock in the recording

// No clock on this card is near 4 GHz except the memory's data rate, which is not asked for.
constexpr uint32_t kImpossibleKilohertz = 4000000;

constexpr uint32_t kControlHeaderBytes = sizeof(nvgsp::rm570::rpc_gsp_rm_control_v03_00);
constexpr uint32_t kRequestBytes = kControlHeaderBytes + kParameterBytes;
constexpr uint32_t kReplyBytes = nvgsp::kRpcHdr + kRequestBytes;
static_assert(kReplyBytes == 1600, "length of every recorded reply");
static_assert(kReplyBytes <= nvgsp::DeferredControl::kReplyCapacity, "a good reply must fit the deferred slot");

// At most four queries a second, however many callers ask: games run at the same time.
constexpr uint64_t kMinimumIntervalMilliseconds = 250;
// Counted from the send: more than ten times the slowest recorded answer (4.3 ms).
constexpr uint64_t kReplyWaitMilliseconds = 50;
// How long to keep trying for the channel before giving up without sending.
constexpr uint64_t kSendWaitMilliseconds = 50;
constexpr uint32_t kPollIntervalMilliseconds = 2;
// Firmware events handled per look, so one look cannot hold the lock for long.
constexpr uint32_t kMessagesPerLook = 4;

inline bool SameText(const char* left, const char* right) {
    if (!left || !right) return false;
    while (*left && *left == *right) { ++left; ++right; }
    return *left == *right;
}

inline ReadingState CheckSupport(const char* gpu, const char* firmware) {
    if (!SameText(gpu, kObservedGpu)) return ReadingState::UnsupportedGpu;
    if (!SameText(firmware, kObservedFirmware)) return ReadingState::UnsupportedFirmware;
    return ReadingState::Available;
}

// `out` holds kRequestBytes: the control header, then the parameters.
inline void EncodeRequest(uint32_t client, uint32_t subdevice, uint8_t* out) {
    __builtin_memset(out, 0, kRequestBytes);
    nvgsp::rm570::rpc_gsp_rm_control_v03_00 header = {};
    header.hClient = client;
    header.hObject = subdevice;
    header.cmd = kReadClockControl;
    header.paramsSize = kParameterBytes;
    __builtin_memcpy(out, &header, sizeof(header));
    uint8_t* const parameters = out + kControlHeaderBytes;
    nvgsp::Put32(parameters + kClockCountOffset, kOneClock);
    nvgsp::Put32(parameters + kClockDomainOffset, kGraphicsClockDomain);
}

inline bool PlausibleKilohertz(uint32_t kilohertz) { return kilohertz > 0 && kilohertz < kImpossibleKilohertz; }

// `message` is the whole reply (message header, control header, parameters); `bytes` is the length
// the firmware gave it, which may be more than was kept. Nothing past `bytes` is read.
inline Reading DecodeReply(const uint8_t* message, uint32_t bytes, uint32_t client, uint32_t subdevice) {
    Reading reading;
    auto fail = [&reading](ReadingState state, uint32_t firmwareStatus = 0) {
        reading.state = state;
        reading.firmwareStatus = firmwareStatus;
        return reading;
    };
    if (bytes < nvgsp::kRpcHdr) return fail(ReadingState::WrongLength);
    // Errors first: a refused query may come back shorter, and its code says more than its length.
    const uint32_t rpcResult = nvgsp::Get32(message + offsetof(nvgsp::rm570::rpc_message_header_v, rpc_result));
    if (rpcResult) return fail(ReadingState::RpcError, rpcResult);
    if (bytes < nvgsp::kRpcHdr + kControlHeaderBytes) return fail(ReadingState::WrongLength);
    nvgsp::rm570::rpc_gsp_rm_control_v03_00 header;
    __builtin_memcpy(&header, message + nvgsp::kRpcHdr, sizeof(header));
    if (header.cmd != kReadClockControl || header.hClient != client || header.hObject != subdevice)
        return fail(ReadingState::WrongEcho);
    if (header.status) return fail(ReadingState::ControlError, header.status);
    if (bytes != kReplyBytes || header.paramsSize != kParameterBytes) return fail(ReadingState::WrongLength);

    const uint8_t* const parameters = message + nvgsp::kRpcHdr + kControlHeaderBytes;
    if (nvgsp::Get32(parameters + kClockCountOffset) != kOneClock ||
        nvgsp::Get32(parameters + kClockDomainOffset) != kGraphicsClockDomain)
        return fail(ReadingState::WrongEcho);
    const uint32_t requested = nvgsp::Get32(parameters + kRequestedClockOffset);
    const uint32_t requestedCopy = nvgsp::Get32(parameters + kRequestedClockCopyOffset);
    const uint32_t measured = nvgsp::Get32(parameters + kMeasuredClockOffset);
    if (!PlausibleKilohertz(requested) || !PlausibleKilohertz(requestedCopy) || !PlausibleKilohertz(measured))
        return fail(ReadingState::OutOfRange);
    // We do not know which of the two would be the request if they ever differed.
    if (requested != requestedCopy) return fail(ReadingState::RequestsDisagree);
    reading.state = ReadingState::Available;
    reading.requestedKilohertz = requested;
    reading.measuredKilohertz = measured;
    return reading;
}

struct Target {
    const char* gpu;
    const char* firmware;
    uint32_t client;
    uint32_t subdevice;
};

// The query, its rate limit and its cached result. Callers are serialised (live: g_busy).
// All-zero is the initial state, because the kernel does not run constructors for globals.
//
// Port:
//   uint64_t NowMicroseconds();
//   bool Stopping();                            shutdown wants the firmware: finish at once
//   void SleepMilliseconds(uint32_t);           never called with the channel locked
//   bool TryLockChannel(); void UnlockChannel();   must not wait
//   nvgsp::RpcChannel* Channel();               locked; nullptr when the firmware is not running
//   void RefreshPointers(); void RefreshMessages();   locked; drop stale cached queue memory
//   void RingDoorbell();                        locked
//   uint8_t* Buffer(); uint32_t BufferBytes();  locked; room for the largest message
//   void OnEvent(const uint8_t*, uint32_t);     locked; a firmware event that arrived meanwhile
class Reader {
public:
    struct Statistics {
        uint32_t queries;                  // sent to the firmware
        uint32_t failures;                 // attempts that gave no reading
        uint32_t replyMicrosecondsLast;    // send to collected, including the sleep between looks
        uint32_t replyMicrosecondsMaximum;
        uint32_t lockMicrosecondsMaximum;  // longest single hold of the channel lock by the reader
    };

    template <class Port>
    Reading Read(Port& port, const Target& target) {
        const uint64_t now = Milliseconds(port);
        // Failures are limited too: a firmware that does not answer must not be asked in a loop.
        if (attempted_ && now - lastAttemptMilliseconds_ < kMinimumIntervalMilliseconds) return last_;
        attempted_ = true;
        lastAttemptMilliseconds_ = now;
        const ReadingState support = CheckSupport(target.gpu, target.firmware);
        if (support == ReadingState::Available) {
            last_ = Query(port, target);
        } else {
            last_ = Reading{};
            last_.state = support;
        }
        last_.atMilliseconds = Milliseconds(port);
        if (last_.Available()) lastKnown_ = last_;
        else ++statistics_.failures;
        return last_;
    }

    // The last result while it still describes the present; asks the firmware nothing.
    Reading Latest(uint64_t nowMilliseconds) const { return ReadingAt(last_, nowMilliseconds); }
    // The last clock that was read, however old. Show it only together with its age.
    const Reading& LastKnown() const { return lastKnown_; }
    const Statistics& Stats() const { return statistics_; }

private:
    template <class Port>
    static uint64_t Milliseconds(Port& port) { return port.NowMicroseconds() / 1000; }

    enum class Step : uint8_t { Retry, Sent, Done };

    template <class Port>
    Reading Query(Port& port, const Target& target) {
        const uint64_t start = port.NowMicroseconds();
        uint64_t deadline = start + kSendWaitMilliseconds * 1000;
        uint64_t sentAt = 0;
        Reading reading;
        for (;;) {
            // A query already sent is left to the channel, which puts its reply aside.
            if (port.Stopping()) { reading.state = ReadingState::ShuttingDown; return reading; }
            if (port.TryLockChannel()) {
                const uint64_t lockedAt = port.NowMicroseconds();
                const Step step = sentAt ? Collect(port, target, reading) : Send(port, target, reading);
                port.UnlockChannel();
                const uint64_t unlockedAt = port.NowMicroseconds();
                KeepMaximum(statistics_.lockMicrosecondsMaximum, uint32_t(unlockedAt - lockedAt));
                if (step == Step::Done) {
                    if (sentAt) {
                        statistics_.replyMicrosecondsLast = uint32_t(unlockedAt - sentAt);
                        KeepMaximum(statistics_.replyMicrosecondsMaximum, statistics_.replyMicrosecondsLast);
                    }
                    return reading;
                }
                if (step == Step::Sent) {
                    // A new limit: time spent trying for the lock says nothing about the firmware.
                    sentAt = unlockedAt;
                    deadline = sentAt + kReplyWaitMilliseconds * 1000;
                }
            }
            if (port.NowMicroseconds() >= deadline) {
                // A late reply still lands in the channel's deferred slot, not in another caller's wait.
                reading.state = sentAt ? ReadingState::NoReply : ReadingState::ChannelBusy;
                return reading;
            }
            port.SleepMilliseconds(kPollIntervalMilliseconds);
        }
    }

    static void KeepMaximum(uint32_t& maximum, uint32_t value) { if (value > maximum) maximum = value; }

    struct NoWait { bool operator()() const { return false; } };   // never spin with the lock held

    // Move whatever has arrived out of the queue. The channel puts our reply aside; everything
    // else is a firmware event for the usual handler.
    template <class Port>
    static void HandleArrivals(Port& port, nvgsp::RpcChannel& channel) {
        port.RefreshPointers();
        NoWait noWait;
        for (uint32_t i = 0; i < kMessagesPerLook && channel.MsgPending() && !channel.DeferredReplyReady(); ++i) {
            port.RefreshMessages();
            uint32_t bytes = 0;
            if (channel.Recv(port.Buffer(), port.BufferBytes(), &bytes, 0, noWait) != nvgsp::QStatus::Ok) return;
            port.OnEvent(port.Buffer(), bytes);
        }
    }

    template <class Port>
    Step Send(Port& port, const Target& target, Reading& reading) {
        nvgsp::RpcChannel* const channel = port.Channel();
        if (!channel) { reading.state = ReadingState::RmNotRunning; return Step::Done; }
        HandleArrivals(port, *channel);
        if (channel->DeferredOutstanding()) {
            // An earlier query timed out. Its answer may have arrived since, but it is old: drop it.
            uint32_t bytes = 0;
            if (!channel->TakeDeferredReply(reply_, sizeof(reply_), &bytes)) {
                reading.state = ReadingState::PreviousUnanswered;
                return Step::Done;
            }
        }
        EncodeRequest(target.client, target.subdevice, request_);
        NoWait noWait;
        auto doorbell = [&port] { port.RingDoorbell(); };
        if (channel->SendDeferredControl(kReadClockControl, request_, sizeof(request_), noWait, doorbell) != nvgsp::QStatus::Ok) {
            reading.state = ReadingState::SendFailed;
            return Step::Done;
        }
        ++statistics_.queries;
        return Step::Sent;
    }

    template <class Port>
    Step Collect(Port& port, const Target& target, Reading& reading) {
        nvgsp::RpcChannel* const channel = port.Channel();
        if (!channel) { reading.state = ReadingState::RmNotRunning; return Step::Done; }
        HandleArrivals(port, *channel);
        uint32_t bytes = 0;
        if (!channel->TakeDeferredReply(reply_, sizeof(reply_), &bytes)) return Step::Retry;
        reading = DecodeReply(reply_, bytes, target.client, target.subdevice);
        return Step::Done;
    }

    Reading last_ = {};
    Reading lastKnown_ = {};
    bool attempted_ = false;
    uint64_t lastAttemptMilliseconds_ = 0;
    Statistics statistics_ = {};
    uint8_t request_[kRequestBytes] = {};
    uint8_t reply_[nvgsp::DeferredControl::kReplyCapacity] = {};
};

} // namespace brook::nvclockread
