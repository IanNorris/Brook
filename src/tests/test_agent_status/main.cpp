#include <cassert>
#include <string>
#include "../../kernel/src/agent_status.h"
#include "../../kernel/src/debug_bridge_v3_policy.h"

using namespace brook;

int main() {
    const std::string id(32, 'a'), other(32, 'b');
    AgentStatusModel model;
    AgentStatusCommand command;
    const auto parse = [&](const char* op, const std::string& suffix = {}, const std::string& owner = {}) {
        return ParseAgentStatus((std::string(op) + " " + (owner.empty() ? id : owner) + suffix).c_str(), command);
    };
    assert(!parse("begin", " 0a"));
    assert(!parse("begin", " 7f"));
    assert(!parse("begin", " c2a0"));
    assert(!parse("begin", " 7"));
    assert(!parse("begin", " 7x"));
    assert(!parse("begin", " 6161", std::string(31, 'a')));
    assert(!parse("begin", " " + std::string(2 * AgentTextLimit + 2, '4')));
    assert(parse("begin", " " + std::string(2 * AgentTextLimit, '4')));
    assert(!parse("step", " 86401 ok 41"));
    assert(!parse("step", " 4294967297 ok 41"));
    assert(!parse("step", " 0 unknown 41"));
    assert(!parse("progress", " 101"));
    assert(!parse("status", " "));
    assert(!parse("prompt", " other 41"));

    const std::string wire = "@" + std::string(23, '7') + " bridge guard " + id + " " +
        AgentStatusPrefix + "step " + id + " 86400 skipped " + std::string(2 * AgentTextLimit, '4') + "\n";
    assert(DebugBridgeV3CommandAllowed(wire.c_str(), wire.size(), 1));
    assert(!DebugBridgeV3CommandAllowed(wire.c_str(), wire.size(), 0));

    assert(parse("begin", " 41") && model.Run(command, 1) == 0);
    assert(parse("begin", " 42", other) && model.Run(command, 120) == -16);
    assert(parse("step", " 10 ok 42") && model.Run(command, 40) == -11);
    assert(model.Run(command, 120) == 0);
    assert(model.Read(2120).elapsed == 2);
    assert(parse("next", " 43") && model.Run(command, 2444) == 0);
    assert(parse("step", " 0 failed 43") && model.Run(command, 3120) == 0);
    auto view = model.Read(3120);
    assert(AgentEqual(view.current, "C") && AgentEqual(view.previous, "B") && !*view.next);
    assert(view.previousSeconds == 3 && view.outcome == AgentOutcome::Failed);
    assert(parse("prompt", " skip 44") && model.Run(command, 3320) == 0);
    const auto painted = model.Read(3320);
    const auto token = painted.promptId;
    auto stale = painted;
    ++stale.promptId;
    assert(!model.Choose(stale, AgentButton::Done, 3330));
    assert(model.Run(command, 3490) == -16);
    assert(model.Choose(painted, AgentButton::Skip, 3500));
    assert(!model.Choose(painted, AgentButton::Done, 3510));
    assert(model.Read(3520).result == AgentResult::Skipped);
    assert(model.Run(command, 3600) == 0 && model.Read(3601).promptId != token);
    assert(parse("finish", " 45") && model.Run(command, 3800) == 0);
    view = model.Read(3890);
    assert(!view.active && view.visible && view.result == AgentResult::Cancelled);
    assert(!model.Read(8800).visible);
    assert(parse("begin", " 46", other) && model.Run(command, 9000) == 0);
    assert(!model.Read(9000 + AgentLeaseMs).visible);

    AgentStatusModel session;
    assert(parse("begin", " 41") && session.Run(command, 100) == 0);
    assert(parse("step", " 10 ok 42") && session.Run(command, 200) == 0);
    view = session.Read(201);
    assert(session.Choose(view, AgentButton::Manual, 210));
    assert(session.Read(211).manual);
    assert(parse("step", " 10 ok 43") && session.Run(command, 400) == -16);
    assert(session.Choose(view, AgentButton::GiveBack, 410) && !session.Read(410).manual);
    assert(session.Run(command, 500) == 0);
    assert(!session.Choose(view, AgentButton::Manual, 510)); // stale step
    view = session.Read(520);
    assert(session.Choose(view, AgentButton::Manual, 530));
    assert(session.Choose(view, AgentButton::Done, 540));
    assert(!session.Read(541).manual && session.Read(541).result == AgentResult::Done);

    assert(session.ToggleChat(600));
    session.ChatKey(0x22, 'h', INPUT_MOD_CTRL, 610);
    session.ChatKey(0x22, 'h', 0, 620);
    session.ChatKey(0x17, 'i', 0, 630);
    const auto local = session.ChatKey(0x1c, '\n', 0, 640);
    assert(local.id == 1 && local.timeMs == 640 && local.local && AgentEqual(local.text, "hi"));
    assert(parse("say", " 4f4b") && session.Run(command, 700) == 0);
    auto page = session.ReadMessages(0);
    assert(page.count == 2 && page.messages[1].id == 2 && !page.messages[1].local);
    for (uint32_t i = 0; i < AgentMessageLimit + 2; ++i)
        assert(session.Run(command, 800 + i * 100) == 0);
    page = session.ReadMessages(0);
    assert(page.oldest == 5 && page.latest == 12 && page.count == AgentChatRows);
    assert(session.ReadMessages(page.messages[page.count - 1].id).count == AgentChatRows);
    assert(!parse("messages", " 4294967296"));
    assert(parse("messages", " 4294967295") && command.number == UINT32_MAX);
    assert(parse("prompt", " cancel 44") && session.Run(command, 2000) == 0);
    view = session.Read(2000);
    assert(session.Choose(view, AgentButton::Pause, 2001));
    auto paused = session.Read(2002);
    assert(paused.paused && paused.chat && paused.result == AgentResult::Waiting && paused.pauseId == 1);
    assert(session.Read(2300 + AgentLeaseMs).paused && session.Read(2300 + AgentLeaseMs).visible);
    assert(session.Read(2300 + AgentLeaseMs).elapsed == paused.elapsed);
    assert(parse("finish", " 45") && session.Run(command, 2300 + AgentLeaseMs) == -16);
    assert(!parse("ack", " 0"));
    assert(parse("ack", " 2") && session.Run(command, 2400 + AgentLeaseMs) == -2);
    assert(session.Choose(paused, AgentButton::Resume, 2400 + AgentLeaseMs));
    assert(session.Read(2401 + AgentLeaseMs).paused && session.Read(2401 + AgentLeaseMs).resumeRequested);
    assert(parse("ack", " 1") && session.Run(command, 2500 + AgentLeaseMs) == 0);
    assert(!session.Read(2501 + AgentLeaseMs).paused && session.Read(2501 + AgentLeaseMs).acknowledged);
    assert(!session.Read(2501 + AgentLeaseMs).chat && session.Read(2501 + AgentLeaseMs).result == AgentResult::Waiting);
    view = session.Read(2600 + AgentLeaseMs);
    assert(session.Choose(view, AgentButton::Pause, 2600 + AgentLeaseMs));
    paused = session.Read(2600 + AgentLeaseMs);
    assert(paused.pauseId == 2 && !paused.acknowledged);
    assert(session.Run(command, 2601 + AgentLeaseMs) == -2); // previous acknowledgement
    assert(parse("ack", " 2") && session.Run(command, 2602 + AgentLeaseMs) == 0);
    assert(session.Read(2603 + AgentLeaseMs).paused);
    assert(session.Choose(paused, AgentButton::Resume, 2604 + AgentLeaseMs));
    assert(!session.Read(2605 + AgentLeaseMs).paused);
}
