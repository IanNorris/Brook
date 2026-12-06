#pragma once

#include <stdint.h>
#include "core_dump.h"

namespace brook {

enum class CoreLiveState : uint8_t { Idle, Capturing, Queued, Writing, Complete, Failed, Canceled };
constexpr uint64_t CoreLiveMaxMs = 30000;

// Transitions are serialized by the manual dump worker's admission lock.
struct CoreLiveTicket {
    uint32_t id = 0;
    uint16_t pid = 0;
    uint64_t incarnation = 0;
    uint64_t started = 0;
    CoreLiveState state = CoreLiveState::Idle;
    bool notesOnly = true;
    bool cancel = false;

    bool active() const {
        return state == CoreLiveState::Capturing || state == CoreLiveState::Queued ||
            state == CoreLiveState::Writing;
    }

    bool claim(uint16_t target, uint64_t targetIncarnation, bool onlyNotes, uint64_t now) {
        if (active() || !target || !targetIncarnation || id == static_cast<uint32_t>(-1)) return false;
        ++id;
        pid = target;
        incarnation = targetIncarnation;
        started = now;
        notesOnly = onlyNotes;
        cancel = false;
        state = CoreLiveState::Capturing;
        return true;
    }

    bool matches(uint32_t ticket) const { return id && id == ticket; }

    bool requestCancel(uint32_t ticket) {
        if (!matches(ticket) || !active()) return false;
        cancel = true;
        return true;
    }

    int stopError(uint64_t now) const {
        if (cancel) return -125;
        return now - started >= CoreLiveMaxMs ? -110 : 0;
    }

    void finish(int error) {
        state = error == -125 ? CoreLiveState::Canceled :
            error ? CoreLiveState::Failed : CoreLiveState::Complete;
    }
};

struct CoreLiveStatus {
    CoreLiveTicket ticket;
    int error = 0;
    uint64_t bytes = 0, holes = 0;
    CoreDumpDiscarded discarded{};
    uint32_t threads = 0, missingRegisters = 0, mappings = 0;
    const char* stage = "capture";
};

void CoreLiveStart();
int CoreLiveSubmit(uint16_t pid, uint64_t incarnation, const char* path, bool notesOnly,
                   uint32_t& ticket);
bool CoreLiveQuery(uint32_t ticket, CoreLiveStatus& out);
bool CoreLiveCancel(uint32_t ticket);

}
