#pragma once

#include <stdint.h>
#include "core_dump.h"

namespace brook {

enum class CoreLiveState : uint8_t { Idle, Capturing, Queued, Writing, Complete, Failed, Canceled };
constexpr uint64_t CoreLiveMaxMs = 30000;
enum class CoreLiveMode : uint8_t { Notes, CappedPages, Standard, Full };

inline bool CoreLiveDiagnostic(CoreLiveMode mode) {
    return mode == CoreLiveMode::Notes || mode == CoreLiveMode::CappedPages;
}

// Transitions are serialized by the manual dump worker's admission lock.
struct CoreLiveTicket {
    uint32_t id = 0;
    uint16_t pid = 0;
    uint64_t incarnation = 0;
    uint64_t started = 0;
    CoreLiveState state = CoreLiveState::Idle;
    CoreLiveMode mode = CoreLiveMode::Notes;
    bool cancel = false;

    bool active() const {
        return state == CoreLiveState::Capturing || state == CoreLiveState::Queued ||
            state == CoreLiveState::Writing;
    }

    bool claim(uint16_t target, uint64_t targetIncarnation, CoreLiveMode requestedMode, uint64_t now) {
        if (active() || !target || id == static_cast<uint32_t>(-1)) return false;
        ++id;
        pid = target;
        incarnation = targetIncarnation;
        started = now;
        mode = requestedMode;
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
        return CoreLiveDiagnostic(mode) && now - started >= CoreLiveMaxMs ? -110 : 0;
    }

    void finish(int error) {
        state = error == -125 ? CoreLiveState::Canceled :
            error ? CoreLiveState::Failed : CoreLiveState::Complete;
    }
};

struct CoreLiveStatus {
    CoreLiveTicket ticket;
    int error = 0;
    CoreDumpResult dump{};
};

inline const char* CoreLiveModeName(CoreLiveMode mode) {
    switch (mode) {
        case CoreLiveMode::Notes: return "notes-only";
        case CoreLiveMode::CappedPages: return "capped-pages";
        case CoreLiveMode::Standard: return "standard";
        case CoreLiveMode::Full: return "full";
    }
    return "invalid";
}

template<class Reply>
void CoreLiveWriteStatus(Reply& reply, const CoreLiveStatus& status) {
    constexpr const char* states[] = {"idle", "capturing", "queued", "writing", "complete", "failed", "canceled"};
    const auto& job = status.ticket;
    const auto& dump = status.dump;
    reply.text("{"); reply.field("ticket", job.id);
    reply.text(","); reply.field("pid", job.pid);
    reply.text(","); reply.field("incarnation", job.incarnation);
    reply.text(",\"state\":"); reply.quoted(states[static_cast<unsigned>(job.state)]);
    reply.text(",\"mode\":"); reply.quoted(CoreLiveModeName(job.mode));
    reply.text(","); reply.field("cancel_requested", job.cancel);
    reply.text(","); reply.field("errno", uint64_t(-status.error));
    reply.text(","); reply.field("bytes", dump.bytes);
    reply.text(","); reply.field("holes", dump.holes);
    reply.text(","); reply.field("dropped_data_pages", dump.discarded.dataPages);
    reply.text(","); reply.field("dropped_file_pages", dump.discarded.filePages);
    reply.text(","); reply.field("dropped_stack_heap_pages", dump.discarded.stackHeapPages);
    reply.text(","); reply.field("dropped_file_notes", dump.discarded.fileNotes);
    reply.text(","); reply.field("excluded_secret_ranges", dump.discarded.secretRanges);
    reply.text(","); reply.field("excluded_secret_pages", dump.discarded.secretPages);
    reply.text(","); reply.field("threads", dump.threads);
    reply.text(","); reply.field("missing_registers", dump.missingRegisters);
    reply.text(","); reply.field("mappings", dump.mappings);
    reply.text(","); reply.field("duration_ms", dump.durationMs);
    reply.text(",\"exe\":"); reply.quoted(dump.executable);
    reply.text(",\"stage\":"); reply.quoted(dump.stage);
    reply.text("}\n");
}

void CoreLiveStart();
int CoreLiveSubmit(uint16_t pid, uint64_t incarnation, const char* path, CoreLiveMode mode,
                   uint32_t& ticket);
bool CoreLiveQuery(uint32_t ticket, CoreLiveStatus& out);
bool CoreLiveCancel(uint32_t ticket);

}
