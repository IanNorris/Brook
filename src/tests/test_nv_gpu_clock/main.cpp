// The RTX graphics clock query (nv_gsp/nv_gpu_clock_read.h) and the RPC channel's deferred reply
// slot it uses: the request bytes, the reply checks, the rate limit, and the whole exchange with a
// fake firmware on the real message queues. The channel and the reader are zero-filled memory whose
// constructors never run, as in the kernel (NewIn<RpcChannel>, .bss globals).
// Numbers are from the 22 Dec 2026 recording of our own card; the raw recording is not in the tree.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>
#include "nv_gsp/nv_gpu_clock_read.h"
#include "nv_gsp/nv_gsp_chip.h"
#include "nv_gsp/nv_gsp_rmapi.h"

using namespace brook::nvclockread;
using namespace brook::nvgsp;
namespace rm = brook::nvgsp::rm570;

namespace {

constexpr uint32_t kClient = 0xc1d00001, kSubdevice = 0x20800001;
constexpr uint32_t kPstateControl = 0x20802068;
constexpr uint32_t kSlotBytes = 0x1000, kSlotCount = 63;

uint32_t Read32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
void Write32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

template <class T> T* ZeroFilled() {   // as the kernel's NewIn: no constructor
    void* memory = std::aligned_alloc(4096, (sizeof(T) + 4095) / 4096 * 4096);
    assert(memory);
    std::memset(memory, 0, (sizeof(T) + 4095) / 4096 * 4096);
    return static_cast<T*>(memory);
}

// A good reply as recorded, by raw byte offset: 32 message header, 24 control header, 1544 parameters.
std::vector<uint8_t> Reply(uint32_t requested = 1515000, uint32_t measured = 1519444) {
    std::vector<uint8_t> m(1600, 0);
    Write32(&m[0], 0x03000000); Write32(&m[4], rm::RPC_SIGNATURE); Write32(&m[8], 1600);
    Write32(&m[12], 76);
    Write32(&m[32], kClient); Write32(&m[36], kSubdevice); Write32(&m[40], 0x20809004); Write32(&m[48], 1544);
    Write32(&m[56 + 4], 1); Write32(&m[56 + 12], 1);
    Write32(&m[56 + 16], requested); Write32(&m[56 + 20], requested); Write32(&m[56 + 28], measured);
    return m;
}
Reading Decode(const std::vector<uint8_t>& m) { return DecodeReply(m.data(), uint32_t(m.size()), kClient, kSubdevice); }

void TestEncode() {
    std::vector<uint8_t> request(kRequestBytes, 0xee);
    EncodeRequest(kClient, kSubdevice, request.data());
    assert(request.size() == 24 + 1544);
    for (uint32_t offset = 0; offset < request.size(); offset += 4) {
        uint32_t expected = 0;
        switch (offset) {
        case 0: expected = kClient; break;
        case 4: expected = kSubdevice; break;
        case 8: expected = 0x20809004; break;
        case 16: expected = 1544; break;
        case 24 + 4: case 24 + 12: expected = 1; break;
        }
        assert(Read32(&request[offset]) == expected);
    }
}

void ExpectRefused(const std::vector<uint8_t>& m, ReadingState state, uint32_t firmwareStatus = 0) {
    const Reading r = Decode(m);
    assert(r.state == state && !r.Available() && r.firmwareStatus == firmwareStatus);
    assert(r.requestedKilohertz == 0 && r.measuredKilohertz == 0);   // never a number with a refusal
}

void TestDecode() {
    Reading r = Decode(Reply());
    assert(r.Available() && r.requestedKilohertz == 1515000 && r.measuredKilohertz == 1519444);
    assert(RoundedMegahertz(r.measuredKilohertz) == 1519 && RoundedMegahertz(1519500) == 1520);
    // Idle: the two differ by a third on real hardware and both are reported.
    r = Decode(Reply(300000, 181488));
    assert(r.Available() && r.requestedKilohertz == 300000 && r.measuredKilohertz == 181488);

    // Every wrong length, including one byte either side and one that the slot could not keep whole.
    for (uint32_t bytes : {0u, 31u, 32u, 55u, 56u, 1599u}) {
        const std::vector<uint8_t> whole = Reply();
        const std::vector<uint8_t> cut(whole.begin(), whole.begin() + bytes);   // exact heap size: overreads show in ASan
        ExpectRefused(cut, ReadingState::WrongLength);
    }
    std::vector<uint8_t> m = Reply(); m.resize(1601); ExpectRefused(m, ReadingState::WrongLength);
    m = Reply(); m.resize(5000); ExpectRefused(m, ReadingState::WrongLength);
    m = Reply(); Write32(&m[48], 1540); ExpectRefused(m, ReadingState::WrongLength);

    m = Reply(); Write32(&m[16], 0x57); ExpectRefused(m, ReadingState::RpcError, 0x57);
    m = Reply(); Write32(&m[44], 0x56); ExpectRefused(m, ReadingState::ControlError, 0x56);
    m.resize(56); ExpectRefused(m, ReadingState::ControlError, 0x56);   // refused and shortened: the code survives

    m = Reply(); Write32(&m[32], kClient + 1); ExpectRefused(m, ReadingState::WrongEcho);
    m = Reply(); Write32(&m[36], kSubdevice + 1); ExpectRefused(m, ReadingState::WrongEcho);
    m = Reply(); Write32(&m[40], kPstateControl); ExpectRefused(m, ReadingState::WrongEcho);
    m = Reply(); Write32(&m[56 + 4], 2); ExpectRefused(m, ReadingState::WrongEcho);
    m = Reply(); Write32(&m[56 + 12], 16); ExpectRefused(m, ReadingState::WrongEcho);   // another clock's answer

    for (uint32_t offset : {16u, 20u, 28u})
        for (uint32_t bad : {0u, 4000000u, 0xffffffffu}) {
            m = Reply(); Write32(&m[56 + offset], bad);
            ExpectRefused(m, ReadingState::OutOfRange);
        }
    assert(Decode(Reply(1, 3999999)).Available());
    m = Reply(); Write32(&m[56 + 20], 1200000); ExpectRefused(m, ReadingState::RequestsDisagree);
}

void TestSupport() {
    // The production table is what the live code passes.
    assert(CheckSupport(kChipTu104.name, kChipTu104.fw_version) == ReadingState::Available);
    assert(CheckSupport("tu104", "570.145") == ReadingState::UnsupportedFirmware);
    assert(CheckSupport("tu104", "570.14") == ReadingState::UnsupportedFirmware);
    assert(CheckSupport("tu104", "570.1440") == ReadingState::UnsupportedFirmware);
    assert(CheckSupport("tu104", nullptr) == ReadingState::UnsupportedFirmware);
    assert(CheckSupport("tu102", "570.144") == ReadingState::UnsupportedGpu);
    assert(CheckSupport(nullptr, "570.144") == ReadingState::UnsupportedGpu);
}

// The firmware's side of the queues, written from the layout comment in nv_gsp_queue.h.
struct FakeFirmware {
    uint8_t* commands; uint8_t* messages;
    uint32_t commandSequence = 0, messageSequence = 0;
    std::vector<std::vector<uint8_t>> received;   // whole messages
    explicit FakeFirmware(const QueueShm& q) : commands(q.cmdq()), messages(q.msgq()) {
        rm::msgqTxHeader header = {};
        header.size = 0x40000; header.msgSize = kSlotBytes; header.msgCount = kSlotCount; header.rxHdrOff = 32; header.entryOff = kSlotBytes;
        std::memcpy(messages, &header, sizeof(header));
    }
    bool TakeRequest() {
        const uint32_t slot = Read32(messages + 32);
        if (Read32(commands + 16) == slot) return false;
        const uint8_t* element = commands + kSlotBytes * (1 + slot);
        assert(Read32(element + 40) == 1 && Read32(element + 36) == commandSequence++);
        const uint8_t* message = element + 48;
        received.emplace_back(message, message + Read32(message + 8));
        Write32(messages + 32, (slot + 1) % kSlotCount);
        return true;
    }
    void Send(std::vector<uint8_t> m) {
        const uint32_t count = uint32_t((48 + m.size() + kSlotBytes - 1) / kSlotBytes);
        std::vector<uint8_t> element(count * kSlotBytes, 0);
        Write32(&m[8], uint32_t(m.size()));
        Write32(&element[36], messageSequence++); Write32(&element[40], count);
        std::memcpy(&element[48], m.data(), m.size());
        uint64_t sum = 0, word;
        for (size_t i = 0; i < element.size(); i += 8) { std::memcpy(&word, &element[i], 8); sum ^= word; }
        Write32(&element[32], uint32_t(sum >> 32) ^ uint32_t(sum));
        const uint32_t slot = Read32(messages + 16);
        for (uint32_t i = 0; i < count; ++i)
            std::memcpy(messages + kSlotBytes * (1 + (slot + i) % kSlotCount), &element[i * kSlotBytes], kSlotBytes);
        Write32(messages + 16, (slot + count) % kSlotCount);
    }
    void SendEvent(uint32_t function) {
        std::vector<uint8_t> m(64, 0);
        Write32(&m[0], 0x03000000); Write32(&m[4], rm::RPC_SIGNATURE); Write32(&m[12], function);
        Send(m);
    }
};

struct Machine {   // queues, channel, reader and Port over a clock the test moves
    uint8_t* memory = ZeroFilled<uint8_t[0x81000]>()[0];
    QueueShm queues;
    RpcChannel* channel = ZeroFilled<RpcChannel>();
    Reader* reader = ZeroFilled<Reader>();
    std::vector<uint8_t> buffer = std::vector<uint8_t>(2 * kMaxElemBytes);
    FakeFirmware* firmware = nullptr;
    // what the firmware answers to a clock query, and how long after it arrived
    std::deque<std::vector<uint8_t>> replies;
    uint64_t replyDelayMicroseconds = 1000;
    uint64_t now = 5000000;
    struct Due { uint64_t at; std::vector<uint8_t> message; };
    std::deque<Due> due;
    bool locked = false, lockTaken = false, running = true;
    uint32_t doorbells = 0, tries = 0;
    std::vector<uint32_t> events;

    Machine() {
        assert(InitQueueShm(memory, 0x10a000000ull, 0x81000, &queues));
        channel->Attach(queues);
        firmware = new FakeFirmware(queues);
    }
    ~Machine() { std::free(memory); std::free(channel); std::free(reader); delete firmware; }

    void RunFirmware() {
        while (firmware->TakeRequest())
            if (Read32(&firmware->received.back()[40]) == kReadClockControl && !replies.empty()) {
                due.push_back({now + replyDelayMicroseconds, replies.front()});
                replies.pop_front();
            }
        while (!due.empty() && due.front().at <= now) { firmware->Send(due.front().message); due.pop_front(); }
    }

    uint64_t NowMicroseconds() { return now; }
    void SleepMilliseconds(uint32_t milliseconds) { assert(!locked && milliseconds > 0); now += milliseconds * 1000; RunFirmware(); }
    bool TryLockChannel() { assert(!locked); ++tries; if (lockTaken) return false; locked = true; return true; }
    void UnlockChannel() { assert(locked); locked = false; }
    RpcChannel* Channel() { assert(locked); return running ? channel : nullptr; }
    void RefreshPointers() { assert(locked); }
    void RefreshMessages() { assert(locked); }
    void RingDoorbell() { assert(locked); ++doorbells; }
    uint8_t* Buffer() { assert(locked); return buffer.data(); }
    uint32_t BufferBytes() { return uint32_t(buffer.size()); }
    void OnEvent(const uint8_t* m, uint32_t) { assert(locked); events.push_back(Read32(m + 12)); }

    Reading Read(const char* gpu = kChipTu104.name, const char* version = kChipTu104.fw_version) {
        return reader->Read(*this, Target{gpu, version, kClient, kSubdevice});
    }
    void PassMilliseconds(uint64_t milliseconds) { now += milliseconds * 1000; RunFirmware(); }
};

void TestExchange() {
    Machine m;
    assert(m.reader->Latest(5000).state == ReadingState::NotRead);
    m.replies = {Reply()};
    m.firmware->SendEvent(rm::NV_VGPU_MSG_EVENT_OS_ERROR_LOG);   // already waiting when we look
    const Reading r = m.Read();
    assert(r.Available() && r.requestedKilohertz == 1515000 && r.measuredKilohertz == 1519444);
    assert(m.doorbells == 1 && m.firmware->received.size() == 1);
    assert(m.events.size() == 1 && m.events[0] == uint32_t(rm::NV_VGPU_MSG_EVENT_OS_ERROR_LOG));   // not lost
    const std::vector<uint8_t>& sent = m.firmware->received[0];
    std::vector<uint8_t> expected(kRequestBytes);
    EncodeRequest(kClient, kSubdevice, expected.data());
    assert(sent.size() == 1600 && Read32(&sent[12]) == 76 && !std::memcmp(&sent[32], expected.data(), kRequestBytes));
    assert(!m.channel->DeferredOutstanding() && !m.locked);
    const auto& s = m.reader->Stats();
    assert(s.queries == 1 && s.failures == 0 && s.replyMicrosecondsLast >= 1000 && s.replyMicrosecondsLast < 10000);
    // Fresh for three seconds, then no longer "the clock now".
    assert(m.reader->Latest(r.atMilliseconds + 3000).Available());
    assert(m.reader->Latest(r.atMilliseconds + 3001).state == ReadingState::NotRead);
    assert(m.reader->Latest(r.atMilliseconds - 1).state == ReadingState::NotRead);
}

void TestRateLimit() {
    Machine m;
    for (int i = 0; i < 100; ++i) m.replies.push_back(Reply(1515000, 1519000 + uint32_t(i)));
    const Reading first = m.Read();
    const Reading again = m.Read();
    assert(m.firmware->received.size() == 1);
    assert(again.Available() && again.measuredKilohertz == first.measuredKilohertz && again.atMilliseconds == first.atMilliseconds);
    // A caller asking every millisecond for two seconds causes at most four queries a second.
    const uint64_t end = m.now + 2000000;
    while (m.now < end) { m.Read(); m.PassMilliseconds(1); }
    assert(m.firmware->received.size() >= 6 && m.firmware->received.size() <= 9);
    // Failures count too, and a refusal without a query is also cheap.
    Machine silent;
    assert(silent.Read().state == ReadingState::NoReply && silent.Read().state == ReadingState::NoReply);
    assert(silent.firmware->received.size() == 1 && silent.reader->Stats().failures == 1);
}

void TestRefusals() {
    struct Case { std::vector<uint8_t> reply; ReadingState state; };
    std::vector<uint8_t> refused = Reply(); Write32(&refused[44], 0x56);
    std::vector<uint8_t> rejected = Reply(); Write32(&rejected[16], 0x57);
    std::vector<uint8_t> shorter = Reply(); shorter.resize(1596);
    std::vector<uint8_t> nameless = Reply(); nameless.resize(36);   // too short to say which control it answers
    std::vector<uint8_t> longer = Reply(); longer.resize(1604);
    std::vector<uint8_t> huge = Reply(); huge.resize(9000);         // several slots, more than is kept
    for (const Case& c : {Case{refused, ReadingState::ControlError}, Case{rejected, ReadingState::RpcError},
                          Case{shorter, ReadingState::WrongLength}, Case{nameless, ReadingState::WrongLength},
                          Case{longer, ReadingState::WrongLength}, Case{huge, ReadingState::WrongLength}}) {
        Machine m;
        m.replies = {c.reply, Reply()};
        assert(m.Read().state == c.state);
        assert(!m.reader->Latest(m.now / 1000).Available());
        m.PassMilliseconds(300);
        assert(m.Read().Available());   // one bad reply does not poison the next query
    }
    Machine m;
    assert(m.Read("tu104", "571.0").state == ReadingState::UnsupportedFirmware);
    m.PassMilliseconds(300);
    assert(m.Read("tu102", "570.144").state == ReadingState::UnsupportedGpu);
    assert(m.firmware->received.empty() && m.doorbells == 0 && m.tries == 0);   // nothing sent, no lock tried
    m.PassMilliseconds(300);
    m.running = false;
    assert(m.Read().state == ReadingState::RmNotRunning && m.doorbells == 0);
}

void TestNeverWaitsForTheLock() {
    Machine m;
    m.lockTaken = true;
    const uint64_t start = m.now;
    assert(m.Read().state == ReadingState::ChannelBusy);
    assert(m.now - start <= 60000 && m.firmware->received.empty());
    // Ring full: nothing is sent, no sequence number is used up, nothing is left outstanding.
    Machine full;
    Write32(full.queues.cmdq() + 16, kSlotCount - 1);
    const uint32_t sequence = full.channel->cmdq_seq();
    Reading r;
    full.reader->Read(full, Target{"tu104", "570.144", kClient, kSubdevice});
    r = full.reader->Latest(full.now / 1000);
    assert(r.state == ReadingState::SendFailed && full.channel->cmdq_seq() == sequence && !full.channel->DeferredOutstanding());
}

void TestLateReply() {
    Machine m;
    m.replies = {Reply(1200000, 1199999), Reply()};
    m.replyDelayMicroseconds = 400000;
    const uint64_t start = m.now;
    assert(m.Read().state == ReadingState::NoReply && m.now - start <= 60000);
    m.PassMilliseconds(250);
    assert(m.Read().state == ReadingState::PreviousUnanswered && m.firmware->received.size() == 1);   // no pile-up
    m.PassMilliseconds(400);
    m.replyDelayMicroseconds = 1000;
    const Reading r = m.Read();   // the old answer is dropped, not reported as the clock now
    assert(r.Available() && r.requestedKilohertz == 1515000 && m.firmware->received.size() == 2);
}

// Another part of the kernel sends an ordinary waiting control while our reply is on its way.
void TestOtherCallersKeepTheirOwnReply() {
    for (uint32_t clockReplyBytes : {1600u, 36u}) {
        Machine m;
        std::vector<uint8_t> request(kRequestBytes);
        EncodeRequest(kClient, kSubdevice, request.data());
        auto noWait = [] { return false; };
        auto bell = [] {};
        assert(m.channel->SendDeferredControl(kReadClockControl, request.data(), kRequestBytes, noWait, bell) == QStatus::Ok);
        assert(m.channel->SendDeferredControl(kReadClockControl, request.data(), kRequestBytes, noWait, bell) == QStatus::Timeout);
        struct Wait {   // both answers arrive while the other caller waits, ours first
            Machine& m; uint32_t clockReplyBytes;
            bool operator()() {
                while (m.firmware->TakeRequest()) {}
                assert(m.firmware->received.size() == 2);
                std::vector<uint8_t> clock = Reply(); clock.resize(clockReplyBytes);
                m.firmware->Send(clock);
                std::vector<uint8_t> pstate = m.firmware->received[1];
                Write32(&pstate[16], 0); Write32(&pstate[56], 0x100);
                m.firmware->Send(pstate);
                return true;
            }
        } wait{m, clockReplyBytes};
        std::vector<uint8_t> scratch(kRmApiBuf);
        RmApi<Wait, decltype(bell)> api(m.channel, m.buffer.data(), uint32_t(m.buffer.size()), wait, bell, scratch.data());
        uint32_t pstate = 0;
        assert(api.Control(kClient, kSubdevice, kPstateControl, &pstate, sizeof(pstate)) && pstate == 0x100);
        uint32_t bytes = 0;
        std::vector<uint8_t> kept(DeferredControl::kReplyCapacity);
        assert(m.channel->TakeDeferredReply(kept.data(), uint32_t(kept.size()), &bytes) && bytes == clockReplyBytes);
        assert(!m.channel->TakeDeferredReply(kept.data(), uint32_t(kept.size()), &bytes));
        assert(!m.channel->DeferredOutstanding() && !m.channel->MsgPending());
    }
}

void TestText() {
    for (uint32_t i = 0; i <= uint32_t(ReadingState::RequestsDisagree); ++i) {
        assert(std::strcmp(ReadingStateText(ReadingState(i)), "unknown"));
        for (uint32_t j = 0; j < i; ++j) assert(std::strcmp(ReadingStateText(ReadingState(i)), ReadingStateText(ReadingState(j))));
    }
    assert(!std::strcmp(ReadingStateText(ReadingState(200)), "unknown"));
}

} // namespace

int main() {
    TestEncode();
    TestDecode();
    TestSupport();
    TestExchange();
    TestRateLimit();
    TestRefusals();
    TestNeverWaitsForTheLock();
    TestLateReply();
    TestOtherCallersKeepTheirOwnReply();
    TestText();
    std::puts("test_nv_gpu_clock: ok");
    return 0;
}
