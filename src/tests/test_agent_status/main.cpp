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
    const auto token = model.Read(3320).promptId;
    assert(!model.Choose(token + 1, false, 3330));
    assert(model.Run(command, 3490) == -16);
    assert(model.Choose(token, true, 3500));
    assert(!model.Choose(token, false, 3510));
    assert(model.Read(3520).result == AgentResult::Skipped);
    assert(model.Run(command, 3600) == 0 && model.Read(3601).promptId != token);
    assert(parse("finish", " 45") && model.Run(command, 3800) == 0);
    view = model.Read(3890);
    assert(!view.active && view.visible && view.result == AgentResult::Cancelled);
    assert(!model.Read(8800).visible);
    assert(parse("begin", " 46", other) && model.Run(command, 9000) == 0);
    assert(!model.Read(9000 + AgentLeaseMs).visible);
}
