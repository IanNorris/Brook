#include "system_notification.h"
#include "compositor.h"
#include "kprintf.h"
#include "spinlock.h"

namespace brook {
namespace {
SpinLock lock{};
SystemNoticeQueue queue;

void Changed()
{
    CompositorMarkDirty();
    CompositorWake();
}
}

uint32_t SystemNoticePublish(const SystemNotice& notice)
{
    SpinLockAcquire(&lock);
    const uint32_t id = queue.Publish(notice);
    SpinLockRelease(&lock);
    if (id) Changed();
    return id;
}

bool SystemNoticeResolve(uint32_t key)
{
    SpinLockAcquire(&lock);
    const bool resolved = queue.Resolve(key);
    SpinLockRelease(&lock);
    if (resolved) Changed();
    return resolved;
}

bool SystemNoticeCurrent(ChromeNotice& content, SystemNoticeSeverity& severity)
{
    SpinLockAcquire(&lock);
    const auto* entry = queue.Current();
    if (entry) {
        content = entry->notice.content;
        content.id = entry->id;
        severity = entry->notice.severity;
    }
    SpinLockRelease(&lock);
    return entry != nullptr;
}

bool SystemNoticeResult(uint32_t id, int32_t& result)
{
    SpinLockAcquire(&lock);
    const bool found = queue.Result(id, result);
    SpinLockRelease(&lock);
    return found;
}

bool SystemNoticeDispatch(uint32_t id, int32_t action)
{
    void (*invoke)(uint32_t) = nullptr;
    SpinLockAcquire(&lock);
    const bool handled = queue.Act(id, action, invoke);
    SpinLockRelease(&lock);
    if (handled) Changed();
    if (invoke) invoke(uint32_t(action));
    return handled;
}

void SystemNoticePrintHistory()
{
    for (uint32_t i = 0; i < SystemNoticeQueue::Capacity; ++i) {
        SpinLockAcquire(&lock);
        const auto e = queue.Entry(i);
        SpinLockRelease(&lock);
        if (!e.id) continue;
        const char* result = e.result == SystemNoticeQueue::Pending ? "pending" :
                             e.result == -3 ? "resolved" : e.result < 0 ? "dismissed" :
                             e.notice.content.actions[e.result];
        KPrintf("notification %x severity=%u [%s] %s: %s\n", e.id,
                unsigned(e.notice.severity), result, e.notice.content.app, e.notice.content.title);
    }
}
} // namespace brook
