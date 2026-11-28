#pragma once
#include "chrome_tray.h"

namespace brook {

struct SystemNotice {
    uint32_t key;
    SystemNoticeSeverity severity;
    ChromeNotice content;
    // Runs after the queue lock is released. The argument is the action index.
    void (*action)(uint32_t);
};

uint32_t SystemNoticePublish(const SystemNotice&);
bool SystemNoticeResolve(uint32_t key);
bool SystemNoticeResult(uint32_t id, int32_t& result);
bool SystemNoticeCurrent(ChromeNotice&, SystemNoticeSeverity&);
bool SystemNoticeDispatch(uint32_t id, int32_t action);
void SystemNoticePrintHistory();

inline constexpr bool SystemNoticeId(uint32_t id) { return (id & 0x80000000u) != 0; }

struct SystemNoticeEntry {
    SystemNotice notice;
    uint32_t id;
    int32_t result; // -2: pending, -1: closed, -3: resolved by producer
};

// Used under the notification lock. Keep completed records until room is
// needed. A full queue cannot evict an unresolved notification.
class SystemNoticeQueue {
public:
    static constexpr uint32_t Capacity = 16;
    static constexpr int32_t Pending = -2;

    uint32_t Publish(const SystemNotice& notice)
    {
        if (!notice.key || notice.content.actionCount > NoticeActionLimit) return 0;
        uint32_t slot = Capacity;
        for (uint32_t i = 0; i < Capacity; ++i) {
            const auto& e = entries[i];
            if (e.id && e.result == Pending && e.notice.key == notice.key) {
                if (Same(e.notice, notice)) return e.id;
                slot = i;
                break;
            }
            if (e.result != Pending && (slot == Capacity || Older(e.id, entries[slot].id)))
                slot = i;
        }
        if (slot == Capacity) return 0;
        sequence = (sequence + 1) & 0x7fffffffu;
        if (!sequence) sequence = 1;
        const uint32_t id = sequence | 0x80000000u;
        entries[slot] = {notice, id, Pending};
        return id;
    }

    const SystemNoticeEntry* Current() const
    {
        const SystemNoticeEntry* best = nullptr;
        for (const auto& e : entries) {
            if (!e.id || e.result != Pending) continue;
            if (!best || e.notice.severity > best->notice.severity ||
                (e.notice.severity == best->notice.severity && Older(e.id, best->id))) best = &e;
        }
        return best;
    }

    bool Act(uint32_t id, int32_t action, void (*&invoke)(uint32_t))
    {
        for (auto& e : entries) {
            if (e.id != id || !id || e.result != Pending ||
                action < -1 || action >= int32_t(e.notice.content.actionCount)) continue;
            e.result = action;
            invoke = action >= 0 ? e.notice.action : nullptr;
            return true;
        }
        return false;
    }

    bool Resolve(uint32_t key)
    {
        for (auto& e : entries) {
            if (!e.id || e.result != Pending || e.notice.key != key) continue;
            e.result = -3;
            return true;
        }
        return false;
    }

    bool Result(uint32_t id, int32_t& result) const
    {
        for (const auto& e : entries) {
            if (!id || e.id != id || !SystemNoticeId(e.notice.key)) continue;
            result = e.result;
            return true;
        }
        return false;
    }

    const SystemNoticeEntry& Entry(uint32_t index) const { return entries[index]; }

private:
    static bool Older(uint32_t lhs, uint32_t rhs)
    {
        return !lhs || (rhs && ((rhs - lhs) & 0x7fffffffu) < 0x40000000u && lhs != rhs);
    }

    static bool Equal(const char* lhs, const char* rhs, uint32_t capacity)
    {
        for (uint32_t i = 0; i < capacity; ++i) {
            if (lhs[i] != rhs[i]) return false;
            if (!lhs[i]) return true;
        }
        return true;
    }

    static bool Same(const SystemNotice& a, const SystemNotice& b)
    {
        if (a.severity != b.severity || a.action != b.action ||
            a.content.actionCount != b.content.actionCount ||
            !Equal(a.content.app, b.content.app, sizeof(a.content.app)) ||
            !Equal(a.content.title, b.content.title, sizeof(a.content.title)) ||
            !Equal(a.content.body, b.content.body, sizeof(a.content.body))) return false;
        for (uint32_t i = 0; i < a.content.actionCount; ++i)
            if (!Equal(a.content.actions[i], b.content.actions[i], sizeof(a.content.actions[i]))) return false;
        return true;
    }

    uint32_t sequence = 0;
    SystemNoticeEntry entries[Capacity]{};
};

} // namespace brook
