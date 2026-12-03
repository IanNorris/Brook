#pragma once
#include <stdint.h>

namespace brook {

inline constexpr unsigned RobotDraftBytes = 257;
inline constexpr unsigned RobotActivityRows = 4;

// Also used by the desktop user helper. Keep these layouts fixed-width.
enum class RobotReceipt : uint8_t { Pending, Uncertain, Delivered, Read };
enum class RobotListener : uint8_t { Unknown, Offline, Online };

struct RobotActivity {
    char agent[49]{};
    char session[49]{};
    char step[65]{};
    char status[33]{};
};

struct RobotWorkerView {
    uint64_t attempt{};
    RobotActivity holders[2]{};
    RobotActivity queue[RobotActivityRows]{};
    RobotActivity recent[RobotActivityRows]{};
    char machine[49]{};
    char lastSeen[33]{};
    uint8_t queueCount{}, recentCount{}, paired{}, observed{};
    RobotListener listener{};
    RobotReceipt receipt{};
    uint8_t reserved[4]{};
};

struct RobotRequest {
    uint64_t attempt{};
    char id[33]{};
    char draft[RobotDraftBytes]{};
    uint8_t reserved[6]{};
};

struct RobotComposer {
    char draft[RobotDraftBytes]{};
    char id[33]{};
    unsigned length{};
    uint64_t attempt{};
    bool focused{};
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
static_assert(sizeof(RobotWorkerView) == 2064);
static_assert(sizeof(RobotRequest) == 304);

} // namespace brook
