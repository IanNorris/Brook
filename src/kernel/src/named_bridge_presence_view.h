#pragma once
#include <stdint.h>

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

} // namespace brook
