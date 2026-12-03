#pragma once
#include <stdint.h>

namespace brook {

inline constexpr unsigned RobotDraftBytes = 257;
inline constexpr unsigned RobotActivityRows = 4;
inline constexpr unsigned RobotMessages = 12;
inline constexpr unsigned RobotReadyRows = 3;
inline constexpr unsigned RobotBlockers = 3;
inline constexpr unsigned RobotMessageIdBytes = 22;
inline constexpr unsigned RobotActionBytes = RobotMessages * RobotMessageIdBytes + 1;

// Also used by the desktop user helper. Keep these layouts fixed-width.
enum class RobotReceipt : uint8_t { Pending, Uncertain, Delivered, Read };
enum class RobotListener : uint8_t { Unknown, Offline, Online };
enum class RobotMachine : uint8_t { Unknown, Free, Busy, Down, Limit, Decision };
enum class RobotBlockerKind : uint8_t { Unavailable, Limit, Decision };
enum class RobotAction : uint8_t { None, Read, Decision, Board };

struct RobotActivity {
    char agent[49]{};
    char session[49]{};
    char step[65]{};
    char status[33]{};
};

struct RobotMessage {
    char text[513]{};
    char clock[7]{};
    char id[RobotMessageIdBytes]{};
    uint8_t incoming{}, read{}, clipped{}, reserved[3]{};
};

struct RobotBlocker {
    char reason[97]{};
    char decision[97]{};
    RobotBlockerKind kind{};
    uint8_t reserved{};
};

struct RobotWorkerView {
    uint64_t attempt{}, action{};
    RobotActivity holders[2]{};
    RobotActivity queue[RobotActivityRows]{};
    RobotActivity recent[RobotActivityRows]{};
    RobotActivity active[RobotActivityRows]{};
    RobotActivity ready[RobotReadyRows]{};
    RobotMessage messages[RobotMessages]{};
    RobotBlocker blockers[RobotBlockers]{};
    char machine[49]{};
    uint8_t queueCount{}, queueTotal{}, recentCount{}, messageCount{}, blockerCount{}, unread{};
    uint8_t activeCount{}, activeTotal{}, readyCount{}, readyTotal{};
    uint8_t paired{}, observed{}, threadAvailable{};
    RobotListener listener{};
    RobotReceipt receipt{};
    RobotMachine state{};
    uint8_t reserved[5]{};
};

struct RobotRequest {
    uint64_t attempt{}, action{};
    char id[33]{};
    char draft[RobotDraftBytes]{};
    char argument[RobotActionBytes]{};
    RobotAction kind{};
    uint8_t reserved[4]{};
};

struct RobotComposer {
    char draft[RobotDraftBytes]{};
    char id[33]{};
    unsigned length{};
    uint64_t attempt{};
    bool focused{}, queueOpen{}, activityOpen{}, agentsOpen{};
    uint8_t threadOffset{};
    RobotReceipt receipt{};

    bool Edit(char letter, bool erase)
    {
        if (attempt && receipt == RobotReceipt::Pending) return false;
        if (erase ? length == 0 : letter < ' ' || letter > '~' || length + 1 >= RobotDraftBytes)
            return false;
        if (erase) draft[--length] = 0;
        else { draft[length++] = letter; draft[length] = 0; }
        attempt = 0;
        id[0] = 0;
        return true;
    }

    bool CanSend() const
    {
        if (attempt && receipt == RobotReceipt::Pending) return false;
        for (unsigned i = 0; i < length; ++i) if (draft[i] != ' ') return true;
        return false;
    }

    void Reconcile(const RobotWorkerView& view)
    {
        if (!attempt || view.attempt != attempt) return;
        if (receipt >= RobotReceipt::Delivered && view.receipt < receipt) return;
        receipt = view.receipt;
        if (receipt >= RobotReceipt::Delivered) {
            length = 0;
            draft[0] = 0;
            id[0] = 0;
        }
    }
};

static_assert(sizeof(RobotActivity) == 196);
static_assert(sizeof(RobotMessage) == 548);
static_assert(sizeof(RobotBlocker) == 196);
static_assert(sizeof(RobotWorkerView) == 10584);
static_assert(sizeof(RobotRequest) == 576);

} // namespace brook
