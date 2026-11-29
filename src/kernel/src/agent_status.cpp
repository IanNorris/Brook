#include "agent_status.h"
#include "system_notification.h"
#include "apic.h"
#include "compositor.h"
#include "spinlock.h"
#include "kprintf.h"
#include "scheduler.h"

namespace brook {
namespace {
SpinLock lock;
AgentStatusModel status;

void Changed(bool changed) {
    if (changed) { CompositorMarkDirty(); CompositorWake(); }
}

void Audit(const AgentMessage& message, const char* run) {
    if (message.id)
        KPrintf("AGENT_CHAT run=%s id=%u tick_ms=%lu from=%s text=%s\n", run, message.id, message.timeMs,
                message.local ? "local-seat" : "operator", message.text);
}
}

AgentStatusView AgentStatusSnapshot() {
    SpinLockAcquire(&lock);
    const auto view = status.Read(ApicTickCount());
    SpinLockRelease(&lock);
    return view;
}

int AgentStatusApply(const AgentStatusCommand& command, AgentStatusView* view, AgentMessages* messages) {
    SpinLockAcquire(&lock);
    const auto now = ApicTickCount();
    const auto revision = status.view.revision;
    const int result = status.Run(command, now);
    AgentMessage posted{};
    if (!result) {
        *view = status.Read(now);
        if (command.op == AgentOp::Messages) *messages = status.ReadMessages(command.number);
        if (command.op == AgentOp::Say && revision != status.view.revision)
            posted = status.ReadMessages(status.latest - 1).messages[0];
    }
    const bool changed = revision != status.view.revision;
    SpinLockRelease(&lock);
    Changed(changed);
    Audit(posted, command.id);
#ifndef BROOK_HOST_TEST
    if (posted.id) SystemNoticePublish({0x41474348u,SystemNoticeSeverity::Info,
        {0,0,"Brook","Message from the agent","Open the agent panel to read it",{}},nullptr,6000});
#endif
    if (!result && changed && command.op == AgentOp::Ack)
        KPrintf("AGENT_PAUSE_ACK run=%s pause_id=%u\n", command.id, command.number);
    return result;
}

int AgentStatusWait(const AgentStatusCommand& command, AgentStatusView* view, uint32_t* matched) {
    const uint64_t deadline = ApicTickCount() + command.number;
    for (;;) {
        SpinLockAcquire(&lock);
        const auto now = ApicTickCount();
        const int error = status.Run(command, now);
        *view = status.Read(now);
        *matched = error ? 0 : status.EventsSince(command.since, command.eventMask);
        SpinLockRelease(&lock);
        if (error || *matched || !view->active || now >= deadline) return error;
        // One bounded guest-side long poll. No lock is held while sleeping,
        // so local input, pause and chat remain live. The command transport
        // has a single reader, so use its existing serialized execution model.
        const auto left = deadline - now;
        SchedulerSleepMs(uint32_t(left < 20 ? left : 20));
    }
}

bool AgentStatusChoose(const AgentStatusView& painted, AgentButton button) {
    SpinLockAcquire(&lock);
    const bool accepted = status.Choose(painted, button, ApicTickCount());
    SpinLockRelease(&lock);
    Changed(accepted);
    if (accepted && button != AgentButton::Chat)
        KPrintf("AGENT_SEAT run=%s step=%lu action=%u\n", painted.id, painted.stepId, unsigned(button));
    return accepted;
}

bool AgentStatusToggleChat() {
    SpinLockAcquire(&lock);
    const bool changed = status.ToggleChat(ApicTickCount());
    SpinLockRelease(&lock);
    Changed(changed);
    return changed;
}

void AgentStatusChatKey(uint8_t scan, char ascii, uint8_t modifiers) {
    SpinLockAcquire(&lock);
    const auto revision = status.view.revision;
    const auto message = status.ChatKey(scan, ascii, modifiers, ApicTickCount());
    char run[33]{};
    if (message.id) __builtin_memcpy(run, status.view.id, sizeof(run));
    const bool changed = revision != status.view.revision;
    SpinLockRelease(&lock);
    Changed(changed);
    Audit(message, run);
}

bool AgentStatusBlocksRemoteInput() {
    SpinLockAcquire(&lock);
    status.Expire(ApicTickCount());
    const bool blocked = status.view.manual || status.view.chat || status.view.paused;
    SpinLockRelease(&lock);
    return blocked;
}

bool AgentStatusPaused() {
    SpinLockAcquire(&lock);
    const bool paused = status.view.paused;
    SpinLockRelease(&lock);
    return paused;
}

bool AgentStatusChatFocused() {
    SpinLockAcquire(&lock);
    status.Expire(ApicTickCount());
    const bool focused = status.view.chat;
    SpinLockRelease(&lock);
    return focused;
}

bool AgentStatusAvailable() {
    SpinLockAcquire(&lock);
    status.Expire(ApicTickCount());
    const bool available = status.view.active;
    SpinLockRelease(&lock);
    return available;
}

}
