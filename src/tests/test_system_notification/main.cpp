#include "system_notification.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdio>

using namespace brook;

int main()
{
    static unsigned calls;
    static unsigned selected;
    SystemNoticeQueue queue;
    SystemNotice ostp{1, SystemNoticeSeverity::Warning,
        {0, 2, "Brook", "Audio device found, needs a restart",
            "Restart to enable audio and USB 2", {"Restart now", "Later"}},
        [](uint32_t index) { ++calls; selected = index; }};
    const uint32_t id = queue.Publish(ostp);
    assert(SystemNoticeId(id) && queue.Publish(ostp) == id && queue.Current()->id == id);

    // The production toast uses this geometry and hit-test on primary output.
    // A secondary output's origin never feeds into the calculation.
    ChromeStyle style{};
    style.metrics = &DesktopMetric150;
    const auto rect = ChromeNoticeRect(style, 3840, 2100, ostp.content.actionCount);
    assert(rect.x > 1920 && rect.x + rect.w == 3840 - int(style.M(16)));
    assert(rect.y == int(style.M(16)));
    const auto later = ChromeNoticeActionRect(style, rect, 2, 1);
    const int action = ChromeNoticeHit(style, rect, 2, later.x + 1, later.y + 1);
    assert(action == 1);
    void (*invoke)(uint32_t) = nullptr;
    assert(queue.Act(id, action, invoke) && invoke);
    invoke(action);
    assert(calls == 1 && selected == 1 && !queue.Current());
    assert(!queue.Act(id, 0, invoke));
    SystemNotice physical=ostp;
    physical.key=3;
    physical.localOnly=true;
    const auto protectedId=queue.Publish(physical);
    assert(!queue.Act(protectedId,0,invoke,false) && queue.Current()->id==protectedId);
    assert(!queue.Act(protectedId,-1,invoke,false) && queue.Current()->id==protectedId);
    assert(queue.Act(protectedId,0,invoke,true) && invoke && !queue.Current());
    bool recorded = false;
    for (uint32_t i = 0; i < SystemNoticeQueue::Capacity; ++i)
        if (queue.Entry(i).id == id && queue.Entry(i).result == 1) recorded = true;
    assert(recorded);
    const auto next = queue.Publish(ostp);
    assert(next != id);
    SystemNotice critical{2, SystemNoticeSeverity::Critical, {0, 0, "Brook", "Low disk", "", {}}, nullptr};
    assert(queue.Publish(critical) == queue.Current()->id);
    assert(queue.Resolve(2));
    const auto restart = ChromeNoticeActionRect(style, rect, 2, 0);
    const int restartAction = ChromeNoticeHit(style, rect, 2, restart.x + 1, restart.y + 1);
    assert(restartAction == 0 && queue.Act(next, restartAction, invoke));
    invoke(restartAction);
    assert(calls == 2 && selected == 0);
    int32_t result = 0;
    assert(!queue.Result(next, result)); // trusted producer actions stay internal
    ostp.key = 0x80000001u;
    ostp.action = nullptr;
    const auto service = queue.Publish(ostp);
    assert(queue.Result(service, result) && result == SystemNoticeQueue::Pending);
    assert(queue.Act(service, 1, invoke) && !invoke);
    assert(queue.Result(service, result) && result == 1);
    for (uint32_t i = 0; i < SystemNoticeQueue::Capacity; ++i) {
        ostp.key = i + 1;
        assert(queue.Publish(ostp));
    }
    assert(!queue.Publish(SystemNotice{100, SystemNoticeSeverity::Critical, {}, nullptr}));
    SystemNoticeQueue stack;
    ostp.key = 1;
    const auto older = stack.Publish(ostp, 100);
    critical.timeoutMs = 50;
    const auto newer = stack.Publish(critical, 110);
    assert(stack.Current()->id == newer);
    assert(stack.Next(stack.Current(), true)->id == older);
    assert(!stack.Expire(159) && stack.Expire(160));
    assert(stack.Current()->id == older);
    assert(stack.Next(nullptr, false)->id == newer);
    assert(stack.Next(nullptr, false)->result == -4);
    const auto lower = ChromeNoticeStackRect(style, 3840, 2100, 0, rect.y + rect.h);
    assert(lower.x == rect.x && lower.y == rect.y + rect.h + int(style.M(8)));
    assert(!ChromeNoticeStackRect(style, 3840, 200, 0, rect.y + rect.h).w);
    puts("SYSTEM_NOTIFICATION_PASS primary-right placement, dedupe, action round-trip, retained history");
}
