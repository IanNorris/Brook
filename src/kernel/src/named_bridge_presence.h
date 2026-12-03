#pragma once

#include "agent_status.h" // Bounded bridge word, number, and hex decoding.

namespace brook {

constexpr uint32_t NamedPresenceTextLimit = 48;
constexpr uint32_t NamedPresenceSessionLimit = 4;
constexpr uint32_t NamedPresenceRecentLimit = 6;

enum class NamedPresenceCommandKind { Active, Finish, Leave };
enum class NamedPresenceOutcome { Running, Succeeded, Failed, Expired };

struct NamedPresenceCommand {
    NamedPresenceCommandKind kind{};
    uint32_t intervalSeconds{};
    char session[33]{};
    char operation[33]{};
    char display[NamedPresenceTextLimit + 1]{};
    char machine[NamedPresenceTextLimit + 1]{};
    char name[NamedPresenceTextLimit + 1]{};
    char step[NamedPresenceTextLimit + 1]{};
    bool success{};
};

inline bool NamedPresenceId(const char*& text, char (&id)[33])
{
    if (!AgentWord(text, id, sizeof(id))) return false;
    for (unsigned i = 0; i < 32; ++i)
        if (AgentHex(id[i]) < 0) return false;
    return true;
}

inline bool NamedPresenceText(const char*& text, char (&out)[NamedPresenceTextLimit + 1])
{
    if (text[0] == '-' && (!text[1] || text[1] == ' ')) {
        ++text;
        return true;
    }
    unsigned n = 0;
    while (*text && *text != ' ') {
        if (n == NamedPresenceTextLimit || !text[1]) return false;
        const int hi = AgentHex(text[0]), lo = AgentHex(text[1]);
        if (hi < 0 || lo < 0) return false;
        const int byte = hi * 16 + lo;
        if (byte < 32 || byte > 126) return false;
        out[n++] = char(byte);
        text += 2;
    }
    return n != 0;
}

inline bool ParseNamedPresence(const char* text, NamedPresenceCommand& out)
{
    out = {};
    char verb[8]{};
    if (!AgentWord(text, verb, sizeof(verb)) || *text++ != ' ') return false;
    if (AgentEqual(verb, "active")) {
        out.kind = NamedPresenceCommandKind::Active;
        return AgentNumber(text, out.intervalSeconds, 60) && out.intervalSeconds &&
            *text++ == ' ' && NamedPresenceId(text, out.session) &&
            *text++ == ' ' && NamedPresenceId(text, out.operation) &&
            *text++ == ' ' && NamedPresenceText(text, out.display) && out.display[0] &&
            *text++ == ' ' && NamedPresenceText(text, out.machine) &&
            *text++ == ' ' && NamedPresenceText(text, out.name) &&
            *text++ == ' ' && NamedPresenceText(text, out.step) && !*text;
    }
    if (!NamedPresenceId(text, out.session)) return false;
    if (AgentEqual(verb, "leave")) {
        out.kind = NamedPresenceCommandKind::Leave;
        return !*text;
    }
    if (!AgentEqual(verb, "finish") || *text++ != ' ' ||
        !NamedPresenceId(text, out.operation) || *text++ != ' ') return false;
    out.kind = NamedPresenceCommandKind::Finish;
    out.success = AgentEqual(text, "ok");
    return out.success || AgentEqual(text, "failed");
}

struct NamedPresenceSession {
    NamedPresenceCommand data;
    uint64_t lastSeen{};
    bool occupied{};
    bool active{};
};

struct NamedPresenceRecent {
    NamedPresenceCommand data;
    uint64_t finishedAt{};
    NamedPresenceOutcome outcome{};
};

struct NamedPresenceSnapshot {
    NamedPresenceSession sessions[NamedPresenceSessionLimit]{};
    NamedPresenceRecent recent[NamedPresenceRecentLimit]{}; // Newest first.
    uint32_t recentCount{};
    bool busy{};
};

// Externally serialized by the bridge presence lock. Passive lifecycle only.
// It never changes input ownership or the operator prompts.
class NamedBridgePresence {
    NamedPresenceSnapshot view_{};
    static constexpr uint64_t IdleLifetimeMs = 600000;

    void Close(NamedPresenceSession& row, uint64_t now, NamedPresenceOutcome outcome)
    {
        if (!row.active) return;
        uint32_t count = view_.recentCount;
        if (count < NamedPresenceRecentLimit) view_.recentCount = ++count;
        for (uint32_t i = count - 1; i; --i) view_.recent[i] = view_.recent[i - 1];
        view_.recent[0] = {row.data, now, outcome};
        row.active = false;
        row.lastSeen = now;
    }

    void Expire(uint64_t now)
    {
        for (auto& row : view_.sessions) {
            if (!row.occupied || now < row.lastSeen) continue;
            const uint64_t elapsed = now - row.lastSeen;
            if (elapsed >= IdleLifetimeMs) {
                Close(row, now, NamedPresenceOutcome::Expired);
                row = {};
            } else if (row.active && elapsed >= 3000ull * row.data.intervalSeconds) {
                Close(row, now, NamedPresenceOutcome::Expired);
            }
        }
    }

    bool RecentlyFinished(const NamedPresenceCommand& command) const
    {
        for (uint32_t i = 0; i < view_.recentCount; ++i) {
            auto& entry = view_.recent[i].data;
            if (AgentEqual(entry.session, command.session) &&
                AgentEqual(entry.operation, command.operation)) return true;
        }
        return false;
    }

public:
    // False means every row is actively occupied. Old idle rows may be reused.
    bool Apply(const NamedPresenceCommand& command, uint64_t now)
    {
        Expire(now);
        NamedPresenceSession* row = nullptr;
        NamedPresenceSession* victim = nullptr;
        for (auto& entry : view_.sessions) {
            if (entry.occupied && AgentEqual(entry.data.session, command.session)) row = &entry;
            else if (!entry.active &&
                     (!victim || (victim->occupied && (!entry.occupied || entry.lastSeen < victim->lastSeen))))
                victim = &entry;
        }
        if (command.kind == NamedPresenceCommandKind::Leave) {
            if (row) {
                Close(*row, now, NamedPresenceOutcome::Expired);
                *row = {};
            }
            return true;
        }
        if (command.kind == NamedPresenceCommandKind::Finish) {
            if (row && AgentEqual(row->data.operation, command.operation))
                Close(*row, now, command.success ? NamedPresenceOutcome::Succeeded : NamedPresenceOutcome::Failed);
            return true;
        }
        if (RecentlyFinished(command) || (row && !row->active &&
            AgentEqual(row->data.operation, command.operation))) return true;
        if (!row) row = victim;
        if (!row) return false;
        if (row->active && !AgentEqual(row->data.operation, command.operation))
            Close(*row, now, NamedPresenceOutcome::Expired);
        *row = {command, now, true, true};
        return true;
    }

    void Snapshot(uint64_t now, NamedPresenceSnapshot& output)
    {
        Expire(now);
        output = view_;
        for (const auto& row : output.sessions) output.busy |= row.active;
    }
};

} // namespace brook
