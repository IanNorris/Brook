#include "system_notification.h"
#include "compositor.h"
#include "apic.h"
#include "kprintf.h"
#include "spinlock.h"
#include "vfs.h"

namespace brook {
namespace {
SpinLock lock{};
SystemNoticeQueue queue;
bool hasHistory, hasLive;
bool enabled;

void Changed()
{
    CompositorMarkDirty();
    CompositorWake();
}
}

void SystemNotificationsConfigure()
{
    if (auto* marker = VfsOpen("/etc/brook-notifications")) {
        VfsClose(marker);
        enabled = true;
        KPrintf("Clearwater notification history enabled\n");
    }
}

bool SystemNotificationsEnabled()
{
    return enabled;
}

uint32_t SystemNoticePublish(const SystemNotice& notice)
{
    if (!SystemNotificationsEnabled() && !notice.alwaysShow) return 0;
    SpinLockAcquire(&lock);
    const uint32_t id = queue.Publish(notice, ApicTickCount());
    if (id) {
        __atomic_store_n(&hasHistory,true,__ATOMIC_RELEASE);
        __atomic_store_n(&hasLive,true,__ATOMIC_RELEASE);
    }
    SpinLockRelease(&lock);
    if (id) Changed();
    return id;
}

bool SystemNoticeResolve(uint32_t key)
{
    SpinLockAcquire(&lock);
    const bool resolved = queue.Resolve(key);
    if(resolved)__atomic_store_n(&hasLive,queue.Current()!=nullptr,__ATOMIC_RELEASE);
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

bool SystemNoticeHasHistory()
{
    return __atomic_load_n(&hasHistory, __ATOMIC_ACQUIRE);
}

bool SystemNoticeHasLive()
{
    return __atomic_load_n(&hasLive,__ATOMIC_ACQUIRE);
}

uint32_t SystemNoticeStack(ChromeNoticeCard* out, uint32_t capacity)
{
    SpinLockAcquire(&lock);
    uint32_t count = 0;
    for (auto* entry = queue.Next(nullptr, true); entry && count < capacity; entry = queue.Next(entry, true)) {
        auto& card = out[count++];
        card = {entry->notice.content, entry->notice.severity, entry->id};
        card.content.id = entry->id;
    }
    SpinLockRelease(&lock);
    return count;
}

uint32_t SystemNoticeHistory(ChromeNoticeHistoryItem* out, uint32_t capacity)
{
    SpinLockAcquire(&lock);
    uint32_t count = 0;
    for (auto* entry = queue.Next(nullptr, false); entry && count < capacity; entry = queue.Next(entry, false)) {
        auto& item = out[count++];
        __builtin_memcpy(item.app, entry->notice.content.app, sizeof(item.app)-1);
        __builtin_memcpy(item.title, entry->notice.content.title, sizeof(item.title)-1);
        item.app[sizeof(item.app)-1] = item.title[sizeof(item.title)-1] = 0;
        item.tick = entry->posted;
        item.state = entry->result == SystemNoticeQueue::Pending ? NoticeHistoryState::Pending :
            entry->result == -4 ? NoticeHistoryState::Expired : entry->result == -3 ? NoticeHistoryState::Closed :
            entry->result < 0 ? NoticeHistoryState::Dismissed : NoticeHistoryState::Acted;
    }
    SpinLockRelease(&lock);
    return count;
}

void SystemNoticeTick(uint64_t now)
{
    if (!SystemNoticeHasLive()) return;
    SpinLockAcquire(&lock);
    const bool expired = queue.Expire(now);
    if(expired)__atomic_store_n(&hasLive,queue.Current()!=nullptr,__ATOMIC_RELEASE);
    SpinLockRelease(&lock);
    if (expired) Changed();
}

bool SystemNoticeResult(uint32_t id, int32_t& result)
{
    SpinLockAcquire(&lock);
    const bool found = queue.Result(id, result);
    SpinLockRelease(&lock);
    return found;
}

bool SystemNoticeDispatch(uint32_t id, int32_t action,bool local)
{
    void (*invoke)(uint32_t) = nullptr;
    SpinLockAcquire(&lock);
    const bool handled = queue.Act(id, action, invoke, local);
    if(handled)__atomic_store_n(&hasLive,queue.Current()!=nullptr,__ATOMIC_RELEASE);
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
                             e.result == -4 ? "expired" : e.result == -3 ? "resolved" : e.result < 0 ? "dismissed" :
                             e.notice.content.actions[e.result];
        KPrintf("notification %x severity=%u [%s] %s: %s\n", e.id,
                unsigned(e.notice.severity), result, e.notice.content.app, e.notice.content.title);
    }
}
} // namespace brook
