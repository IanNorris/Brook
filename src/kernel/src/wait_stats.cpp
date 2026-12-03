#include "wait_stats.h"

#include "bridge_reply.h"
#include "debug_bridge_ro_policy.h"
#include "net.h"
#include "process.h"
#include "scheduler.h"
#include "spinlock.h"

namespace brook {
namespace {

IrqSpinLock g_lock{};
WaitStatsSnapshot g_stats{};

constexpr const char* Families[]{"sleep", "futex", "poll_select", "epoll"};
constexpr const char* Buckets[]{"unknown", "zero", "lt_100us", "100us_lt_500us",
    "500us_lt_1ms", "1ms_lt_2ms", "2ms_lt_10ms", "10ms_lt_100ms", "ge_100ms", "indefinite"};
constexpr const char* Outcomes[]{"expired", "woken", "interrupted", "immediate", "error"};
static_assert(sizeof(Families) / sizeof(*Families) == WaitFamilies);
static_assert(sizeof(Buckets) / sizeof(*Buckets) == WaitBuckets);
static_assert(sizeof(Outcomes) / sizeof(*Outcomes) == WaitOutcomes);

void Error(const char* message)
{
    BridgeReplyBuffer<DebugChannelSend> reply;
    reply.text("{\"error\":");
    reply.quoted(message);
    reply.text("}\n");
    reply.send();
}

bool ParseFilter(const char* text, WaitStatsFilter& filter)
{
    if (DebugRoEqual(text, "on") || DebugRoEqual(text, "on all"))
        return true;
    if (DebugRoPrefix(text, "on pid "))
        filter.scope = WaitScope::Process;
    else if (DebugRoPrefix(text, "on tid "))
        filter.scope = WaitScope::Thread;
    else
        return false;
    uint64_t id = 0;
    if (!DebugRoNumber(text, id, 65535) || *text || !id)
        return false;
    auto* task = SchedulerFindProcessReference(static_cast<uint16_t>(id));
    if (!task)
        return false;
    const bool valid = !task->isKernelThread && task->incarnation &&
        (filter.scope != WaitScope::Process || task->tgid == id);
    if (valid) {
        filter.id = static_cast<uint16_t>(id);
        filter.incarnation = task->incarnation;
    }
    ProcessUnref(task);
    return valid;
}

} // namespace

bool g_waitStatsActive = false;

uint64_t WaitStatsBegin()
{
    const auto* task = ProcessCurrent();
    if (!task || task->isKernelThread)
        return 0;
    const WaitStatsIdentity identity{task->pid, task->tgid, task->incarnation,
        task->pid == task->tgid ? task->incarnation : task->leaderIncarnation};
    const auto flags = IrqSpinLockAcquire(&g_lock);
    const uint64_t generation = g_stats.enabled && g_stats.filter.Matches(identity) ? g_stats.generation : 0;
    IrqSpinLockRelease(&g_lock, flags);
    return generation;
}

void WaitStatsEnd(uint64_t generation, WaitFamily family, WaitBucket bucket, WaitOutcome outcome)
{
    const auto flags = IrqSpinLockAcquire(&g_lock);
    WaitStatsCount(g_stats, generation, family, bucket, outcome);
    IrqSpinLockRelease(&g_lock, flags);
}

void DebugWaitStatsStatus()
{
    const auto flags = IrqSpinLockAcquire(&g_lock);
    const auto stats = g_stats;
    IrqSpinLockRelease(&g_lock, flags);
    BridgeReplyBuffer<DebugChannelSend> reply;
    reply.text("{\"wait_stats_api\":1,\"enabled\":");
    reply.text(stats.enabled ? "true" : "false");
    reply.text(",\"saturated\":");
    reply.text(stats.saturated ? "true" : "false");
    reply.text(",");
    reply.field("generation", stats.generation);
    reply.text(",\"scope\":");
    reply.quoted(stats.filter.scope == WaitScope::Process ? "pid" :
                 stats.filter.scope == WaitScope::Thread ? "tid" : "all");
    reply.text(",");
    reply.field("id", stats.filter.id);
    reply.text(",");
    reply.field("incarnation", stats.filter.incarnation);
    reply.text(",\"outcomes\":[");
    for (unsigned outcome = 0; outcome < WaitOutcomes; ++outcome) {
        if (outcome) reply.text(",");
        reply.quoted(Outcomes[outcome]);
    }
    reply.text("],\"buckets\":[");
    for (unsigned bucket = 0; bucket < WaitBuckets; ++bucket) {
        if (bucket) reply.text(",");
        reply.quoted(Buckets[bucket]);
    }
    reply.text("],\"counts\":{");
    for (unsigned family = 0; family < WaitFamilies; ++family) {
        if (family) reply.text(",");
        reply.quoted(Families[family]);
        reply.text(":[");
        for (unsigned bucket = 0; bucket < WaitBuckets; ++bucket) {
            if (bucket) reply.text(",");
            reply.text("[");
            for (unsigned outcome = 0; outcome < WaitOutcomes; ++outcome) {
                if (outcome) reply.text(",");
                reply.number(stats.count[family][bucket][outcome]);
            }
            reply.text("]");
        }
        reply.text("]");
    }
    reply.text("}}\n");
    reply.send();
}

void DebugWaitStatsControl(const char* arguments)
{
    const bool off = DebugRoEqual(arguments, "off");
    const bool reset = DebugRoEqual(arguments, "reset");
    WaitStatsFilter filter{};
    if (!off && !reset && !ParseFilter(arguments, filter)) {
        Error("usage: wait-stats status|off|reset|on [all|pid N|tid N]; use a live global ID");
        return;
    }
    const auto flags = IrqSpinLockAcquire(&g_lock);
    const bool valid = WaitStatsAdvance(g_stats);
    if (valid && !off) {
        if (!reset) {
            g_stats.enabled = true;
            g_stats.filter = filter;
        }
        g_stats.saturated = false;
        for (auto& family : g_stats.count)
            for (auto& bucket : family)
                for (auto& counter : bucket)
                    counter = 0;
    } else {
        g_stats.enabled = false;
    }
    __atomic_store_n(&g_waitStatsActive, g_stats.enabled, __ATOMIC_RELAXED);
    IrqSpinLockRelease(&g_lock, flags);
    if (!valid)
        Error("wait-stats generation exhausted");
    else
        DebugWaitStatsStatus();
}

} // namespace brook
