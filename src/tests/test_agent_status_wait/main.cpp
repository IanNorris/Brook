#include <cassert>
#include <functional>
#include <string>
#include "../../kernel/src/agent_status.h"

using namespace brook;
static uint64_t tick = 100;
static unsigned sleeps;
static std::function<void()> onSleep;
namespace brook {
uint64_t ApicTickCount() { return tick; }
void CompositorMarkDirty() {}
extern "C" void CompositorWake() {}
extern "C" void KPrintf(const char*, ...) {}
extern "C" void SchedulerSleepMs(uint32_t ms) {
    assert(ms && ms <= 20);
    ++sleeps;
    tick += ms;
    if (onSleep) onSleep(); // Exercises input while the real waiter has released its lock.
}
}

static AgentStatusCommand command(const std::string& op, const std::string& args = "") {
    AgentStatusCommand c{};
    assert(ParseAgentStatus((op + " " + std::string(32, 'a') + args).c_str(), c));
    return c;
}
static AgentStatusView apply(const std::string& op, const std::string& args = "") {
    tick += 100;
    AgentStatusView v{};
    AgentMessages m{};
    assert(AgentStatusApply(command(op, args), &v, &m) == 0);
    return v;
}
static uint32_t bit(AgentEvent e) { return 1u << unsigned(e); }
static AgentStatusView wait(uint32_t since, uint32_t mask, uint32_t ms, uint32_t expected) {
    auto c = command("wait", " " + std::to_string(ms) + " " + std::to_string(mask) + " " + std::to_string(since));
    AgentStatusView v{};
    uint32_t matched = ~0u;
    assert(AgentStatusWait(c, &v, &matched) == 0);
    assert(matched == expected);
    return v;
}
int main() {
    AgentStatusCommand parsed{};
    const auto parse = [&](const char* args) {
        return ParseAgentStatus(("wait " + std::string(32, 'a') + " " + args).c_str(), parsed);
    };
    assert(parse("0 127 4294967295"));
    assert(parse("60000 1 0"));
    for (auto bad : {"60001 1 0", "-1 1 0", "1 0 0", "1 128 0", "1 1 4294967296", "1 1", "1 1 0 "})
        assert(!parse(bad));
    auto v = apply("begin", " 41");
    v = apply("step", " 10 ok 42");
    const auto initial = tick;
    wait(0, AgentEventMask, 45, 0);
    assert(tick == initial + 45 && sleeps == 3);
    wait(0, AgentEventMask, 0, 0);
    assert(sleeps == 3);

    // A nonmatching event remains pending, then a matching event releases the wait.
    unsigned pass = 0;
    onSleep = [&] {
        ++pass;
        if (pass == 1) assert(AgentStatusChoose(AgentStatusSnapshot(), AgentButton::Manual));
        if (pass == 3) assert(AgentStatusChoose(AgentStatusSnapshot(), AgentButton::GiveBack));
    };
    v = wait(0, bit(AgentEvent::GiveBack), 200, bit(AgentEvent::GiveBack));
    assert(pass == 3 && v.eventCursor == 2);
    onSleep = {};
    wait(0, bit(AgentEvent::IllDoIt), 0, bit(AgentEvent::IllDoIt));
    wait(v.eventCursor, AgentEventMask, 0, 0);

    const auto beforePause = v.eventCursor;
    onSleep = [&] { assert(AgentStatusChoose(AgentStatusSnapshot(), AgentButton::Pause)); };
    v = wait(beforePause, AgentEventMask, 200, bit(AgentEvent::Pause));
    onSleep = {};
    assert(v.paused && !v.acknowledged);
    assert(AgentStatusChoose(v, AgentButton::Resume));
    wait(v.eventCursor, bit(AgentEvent::Resume), 0, 0); // quick Resume awaits acknowledgement
    v = apply("ack", " 1");
    assert(!v.paused);
    wait(beforePause, AgentEventMask, 0, bit(AgentEvent::Pause) | bit(AgentEvent::Resume));

    const auto beforeChat = v.eventCursor;
    assert(AgentStatusToggleChat());
    AgentStatusChatKey(0, 'h', 0);
    AgentStatusChatKey(0x1c, '\n', 0);
    v = wait(beforeChat, AgentEventMask, 0, bit(AgentEvent::Message));
    apply("say", " 41");
    wait(v.eventCursor, AgentEventMask, 0, 0); // own replies do not wake an input wait
    assert(AgentStatusToggleChat());
    v = apply("prompt", " skip 44");
    assert(AgentStatusChoose(v, AgentButton::Skip));
    v = wait(v.eventCursor, AgentEventMask, 0, bit(AgentEvent::Skip));
    v = apply("prompt", " none 44");
    assert(AgentStatusChoose(v, AgentButton::Done));
    v = wait(v.eventCursor, AgentEventMask, 0, bit(AgentEvent::Done));
    auto c = command("wait", " 0 127 " + std::to_string(v.eventCursor + 1));
    uint32_t found;
    assert(AgentStatusWait(c, &v, &found) == -22 && found == 0);
    c.id[0] = 'b';
    assert(AgentStatusWait(c, &v, &found) == -2 && found == 0);

    v = apply("finish", " 45");
    const auto oldPaint = v;
    const auto previousCursor = v.eventCursor;
    assert(!wait(previousCursor, AgentEventMask, 500, 0).active);
    v = apply("begin", " 46"); // fixed operator ID can start another run
    assert(v.eventCursor == previousCursor && v.latestMessage == 0);
    assert(!AgentStatusChoose(oldPaint, AgentButton::Pause));
    wait(0, AgentEventMask, 0, 0); // previous run events are cleared
    tick += AgentLeaseMs;
    assert(!wait(previousCursor, AgentEventMask, 500, 0).active);
}
