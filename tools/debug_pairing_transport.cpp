#include "debug_pairing_transport.h"

#include <openssl/mem.h>

namespace brook::debug_pairing {
namespace {

constexpr uint64_t FlightStartMs = 4000;
constexpr uint64_t SendCommittedMs = 2000;

uint64_t Deadline(uint64_t now, uint64_t duration)
{
    return now > MaxMonotonicValue - duration ? now : now + duration;
}

}

PairingTransport::PairingTransport(PairingController& controller, PairingSession::Clock clock, void* time,
                                   Receive receive, Send send, void* io)
    : controller_(controller), clock_(clock), time_(time), receive_(receive), send_(send), io_(io),
      generation_(controller.Generation()), deadline_(clock ? Deadline(clock(time), FlightStartMs) : 0) {}

PairingTransport::~PairingTransport()
{
    Cancel();
    OPENSSL_cleanse(s1_, sizeof(s1_));
    OPENSSL_cleanse(c2_, sizeof(c2_));
    OPENSSL_cleanse(s2_, sizeof(s2_));
}

void PairingTransport::Next(Flight step)
{
    flight_ = step;
    offset_ = 0;
}

PairingTransport::Status PairingTransport::Close(Status status)
{
    if (ownsAttempt_) controller_.Abandon(this);
    ownsAttempt_ = false;
    Next(Flight::Closed);
    return status;
}

void PairingTransport::Cancel() { Close(Status::Close); }

PairingTransport::Status PairingTransport::Transfer(uint8_t* bytes, size_t size, bool write)
{
    const size_t remaining = size - offset_;
    const int count = write ? send_(bytes + offset_, remaining, io_) :
        receive_(bytes + offset_, remaining, io_);
    if (count < 0 || size_t(count) > remaining) return Close(Status::Close);
    offset_ += size_t(count);
    return Status::Waiting;
}

PairingTransport::Status PairingTransport::Step()
{
    if (flight_ == Flight::Closed || !clock_ || !receive_ || !send_) return Status::Close;
    const uint64_t now = clock_(time_);
    controller_.Tick();
    if (now >= deadline_ || generation_ != controller_.Generation() ||
        (ownsAttempt_ && !controller_.HasAttempt(this))) return Close(Status::Close);
    switch (flight_) {
        case Flight::C1:
            if (Transfer(c1_, sizeof(c1_), false) == Status::Close) return Status::Close;
            if (offset_ != sizeof(c1_)) return Status::Waiting;
            if (!controller_.Begin(c1_, s1_, this)) return Close(Status::Close);
            ownsAttempt_ = true;
            deadline_ = Deadline(now, AttemptLifetimeMs);
            Next(Flight::S1);
            return Status::Waiting;
        case Flight::S1:
            if (Transfer(s1_, sizeof(s1_), true) == Status::Close) return Status::Close;
            if (offset_ == sizeof(s1_)) Next(Flight::C2);
            return Status::Waiting;
        case Flight::C2:
            if (Transfer(c2_, sizeof(c2_), false) == Status::Close) return Status::Close;
            if (offset_ != sizeof(c2_)) return Status::Waiting;
            if (!controller_.Complete(c2_, s2_, this)) return Close(Status::Close);
            ownsAttempt_ = false;
            generation_ = controller_.Generation();
            deadline_ = Deadline(clock_(time_), SendCommittedMs);
            Next(Flight::S2);
            return Status::Waiting;
        case Flight::S2:
            if (Transfer(s2_, sizeof(s2_), true) == Status::Close) return Status::Close;
            return offset_ == sizeof(s2_) ? Close(Status::Committed) : Status::Waiting;
        case Flight::Closed:
            return Status::Close;
    }
    return Close(Status::Close);
}

} // namespace brook::debug_pairing
