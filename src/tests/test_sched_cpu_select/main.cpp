// int30p: sched_yield fast path and idle-CPU wake placement (sched_cpu_select.h).
//
// Part 1 checks the pure decisions. Part 2 drives them in a model of Brook's
// dispatch mechanism (one global FIFO ready queue, a 1 ms periodic tick per
// CPU, 10 ms RR slices, reschedule IPIs to idle CPUs) with a BG3-like load:
// spinners that loop on sched_yield while workers sleep on futexes and are
// woken in bursts. The model compares the legacy behaviour (toggles off) with
// sched-yield-fast + sched-wake-idle (toggles on).
#include "sched_cpu_select.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <vector>

using namespace brook;

// i7-8086K as Brook enumerates it from the MADT: CPUs 0-5 are the first
// threads (APIC ids 0,2,..,10), CPUs 6-11 their SMT siblings (1,3,..,11).
static SchedCpuTopology Rtx()
{
    const uint32_t ids[12] = {0, 2, 4, 6, 8, 10, 1, 3, 5, 7, 9, 11};
    SchedCpuTopology t;
    SchedTopologyFromApicIds(t, ids, 12, 1);
    return t;
}
static uint64_t Bit(int cpu) { return uint64_t{1} << cpu; }

static void TestTopology()
{
    const auto t = Rtx();
    assert(t.count == 12 && t.All() == 0xFFF);
    assert(t.Siblings(0) == (Bit(0) | Bit(6)) && t.Siblings(11) == (Bit(5) | Bit(11)));
    assert(t.CoreIdle(3, Bit(3) | Bit(9)) && !t.CoreIdle(3, Bit(3)));
    SchedCpuTopology flat;
    const uint32_t ids[4] = {0, 1, 2, 3};
    SchedTopologyFromApicIds(flat, ids, 4, 0);
    for (uint32_t i = 0; i < 4; ++i) assert(flat.Siblings(i) == Bit(int(i)));
}

static void TestSelectIdleCpu()
{
    const auto t = Rtx();
    const uint64_t all = ~uint64_t{0};
    SchedIdlePick why{};
    // Wake placement picks an idle core: prev (CPU 2) is idle but its sibling
    // (CPU 8) is busy, while core 4 (CPUs 4 and 10) is fully idle.
    uint64_t idle = Bit(2) | Bit(4) | Bit(10);
    assert(SchedSelectIdleCpu(t, idle, all, 2, 1, 0, &why) == 4 && why == SchedIdlePick::IdleCore);
    // prev with its whole core idle wins (cache-warm).
    idle = Bit(2) | Bit(8) | Bit(4) | Bit(10);
    assert(SchedSelectIdleCpu(t, idle, all, 2, 1, 0, &why) == 2 && why == SchedIdlePick::PrevCore);
    // No idle core: prev's thread, then any idle thread.
    idle = Bit(2) | Bit(5);
    assert(SchedSelectIdleCpu(t, idle, all, 2, 1, 0, &why) == 2 && why == SchedIdlePick::PrevThread);
    assert(SchedSelectIdleCpu(t, idle, all, 7, 1, 0, &why) == 2 && why == SchedIdlePick::AnyIdle);
    // The caller's CPU is never chosen; affinity is honoured.
    assert(SchedSelectIdleCpu(t, Bit(3) | Bit(9), all, 3, 3) == 9);
    assert(SchedSelectIdleCpu(t, Bit(3) | Bit(9), Bit(9), -1, 0) == 9);
    assert(SchedSelectIdleCpu(t, Bit(3), Bit(9), -1, 0) == -1);
    assert(SchedSelectIdleCpu(t, 0, all, 2, 1) == -1);
    // The BSP is used only when nothing else is idle.
    bool avoided = true;
    assert(SchedSelectIdleCpu(t, Bit(0) | Bit(6) | Bit(7), all, 0, 2, Bit(0), &why, &avoided) == 6 && !avoided);
    assert(SchedSelectIdleCpu(t, Bit(0), all, -1, 2, Bit(0), &why, &avoided) == 0 && avoided);
    // Spreading: with every core idle and no prev hint, successive wakers that
    // pass the CPU they last kicked as prev rotate instead of piling on CPU 0.
    idle = t.All() & ~Bit(0);
    int last = -1, distinct = 0;
    uint64_t seen = 0;
    for (int i = 0; i < 5; ++i) {
        const int cpu = SchedSelectIdleCpu(t, idle, all, last, 0, Bit(0), &why);
        assert(cpu > 0 && why == SchedIdlePick::IdleCore);
        if (!(seen & Bit(cpu))) ++distinct;
        seen |= t.Siblings(uint32_t(cpu));
        idle &= ~Bit(cpu);
        last = cpu;
    }
    assert(distinct == 5 && SchedPopCount(seen) == 10); // five different physical cores
}

static void TestYieldDecision()
{
    // Yield with nothing runnable returns without switching.
    assert(SchedYieldDecide(false, false, 0, 0) == SchedYieldAction::Return);
    assert(SchedYieldDecide(false, false, 3, 0) == SchedYieldAction::Return);
    // Idle CPUs can take every queued task: kick, keep running here.
    assert(SchedYieldDecide(true, false, 1, 1) == SchedYieldAction::Kick);
    assert(SchedYieldDecide(true, false, 3, 9) == SchedYieldAction::Kick);
    // Saturated, or the peer can run only here: rotate.
    assert(SchedYieldDecide(true, false, 2, 1) == SchedYieldAction::Switch);
    assert(SchedYieldDecide(true, false, 1, 0) == SchedYieldAction::Switch);
    assert(SchedYieldDecide(true, true, 1, 9) == SchedYieldAction::Switch);
    assert(SchedKicksNeeded(1, 0, 5) == 1 && SchedKicksNeeded(1, 1, 5) == 0);
    assert(SchedKicksNeeded(4, 1, 2) == 2 && SchedKicksNeeded(0, 0, 3) == 0);
}

// ---------------------------------------------------------------------------
// Model of the dispatch mechanism (1 us resolution).
// ---------------------------------------------------------------------------
namespace model {

enum class Kind { Spinner, Worker };
enum class State { Running, Ready, Blocked };
struct Task {
    Kind kind;
    State state = State::Ready;
    int cpu = -1, last = -1;
    int64_t readySince = 0, sliceStart = 0, workLeft = 0, nextYield = 0;
    uint64_t runUs = 0, yields = 0, switchesOut = 0, migrations = 0;
};
struct Stats {
    std::vector<int64_t> wakeToRun, yieldToRun;
    uint64_t yieldCalls = 0, yieldSwitches = 0, yieldLock = 0, migrations = 0, ipis = 0;
    uint64_t spinnerRun = 0, workerRun = 0, idleCpuUs = 0, workDone = 0;
};
struct Config {
    bool fast = false, wakeIdle = false;
    int cpus = 12, spinners = 4, workers = 8;
    int64_t durationUs = 2000000, spinYieldUs = 2, workUs = 300, burstPeriodUs = 4000;
    int64_t ipiUs = 5, tickUs = 1000, sliceUs = 10000;
};

class Machine {
public:
    explicit Machine(const Config& config) : c(config), topo(Rtx())
    {
        cur.assign(size_t(c.cpus), -1);
        pendingKick.assign(size_t(c.cpus), -1);
        for (int i = 0; i < c.spinners; ++i) tasks.push_back({Kind::Spinner});
        for (int i = 0; i < c.workers; ++i) { tasks.push_back({Kind::Worker}); tasks.back().state = State::Blocked; }
        for (int i = 0; i < c.spinners; ++i) MakeReady(i, 0, false);
    }

    Stats Run()
    {
        for (now = 0; now < c.durationUs; ++now) {
            if (now % c.burstPeriodUs == 0) WakeBurst();
            for (int cpu = 0; cpu < c.cpus; ++cpu) {
                if (pendingKick[size_t(cpu)] >= 0 && now >= pendingKick[size_t(cpu)]) {
                    pendingKick[size_t(cpu)] = -1;
                    if (cur[size_t(cpu)] < 0) Dispatch(cpu);
                }
                if ((now + cpu * 83) % c.tickUs == 0) Tick(cpu);
                Step(cpu);
            }
        }
        for (const auto& t : tasks) s.migrations += t.migrations;
        return s;
    }

    std::vector<Task> tasks;

private:
    const Config c;
    SchedCpuTopology topo;
    std::vector<int> cur;              // task index or -1 (idle)
    std::vector<int64_t> pendingKick;  // IPI arrival time
    std::deque<int> queue;             // global FIFO ready queue
    Stats s;
    int64_t now = 0;
    int lastWaker = 0;

    uint64_t IdleMask(int exclude = -1) const
    {
        uint64_t m = 0;
        for (int i = 0; i < c.cpus; ++i)
            if (cur[size_t(i)] < 0 && i != exclude) m |= Bit(i);
        return m;
    }
    uint64_t PendingMask() const
    {
        uint64_t m = 0;
        for (int i = 0; i < c.cpus; ++i)
            if (pendingKick[size_t(i)] >= 0) m |= Bit(i);
        return m;
    }
    void SendKick(int cpu)
    {
        ++s.ipis; // a second IPI does not delay one already in flight
        if (pendingKick[size_t(cpu)] < 0) pendingKick[size_t(cpu)] = now + c.ipiUs;
    }

    void Kick(int prev, int self)
    {
        if (!c.wakeIdle) { // legacy: the first idle CPU by index
            for (int i = 0; i < c.cpus; ++i)
                if (i != self && cur[size_t(i)] < 0) { SendKick(i); return; }
            return;
        }
        const uint64_t idle = IdleMask(self), pending = PendingMask();
        if (!SchedKicksNeeded(uint32_t(queue.size() ? queue.size() : 1), SchedPopCount(idle & pending),
                              SchedPopCount(idle & ~pending)))
            return;
        const int cpu = SchedSelectIdleCpu(topo, idle, ~pending, prev, self, Bit(0));
        if (cpu >= 0) SendKick(cpu);
    }

    void MakeReady(int t, int waker, bool kick)
    {
        auto& task = tasks[size_t(t)];
        task.state = State::Ready;
        task.readySince = now;
        queue.push_back(t);
        if (kick) Kick(task.last, waker);
    }

    void RunOn(int cpu, int t, bool fromYieldQueue)
    {
        auto& task = tasks[size_t(t)];
        if (task.last >= 0 && task.last != cpu) ++task.migrations;
        const int64_t waited = now - task.readySince;
        if (fromYieldQueue) s.yieldToRun.push_back(waited);
        else if (task.kind == Kind::Worker) s.wakeToRun.push_back(waited);
        task.state = State::Running;
        task.cpu = task.last = cpu;
        task.sliceStart = now;
        task.nextYield = now + c.spinYieldUs;
        cur[size_t(cpu)] = t;
    }

    bool PopFor(int cpu)
    {
        if (queue.empty()) return false;
        const int t = queue.front();
        queue.pop_front();
        auto& task = tasks[size_t(t)];
        const bool yielded = task.kind == Kind::Spinner;
        RunOn(cpu, t, yielded);
        return true;
    }

    void Dispatch(int cpu) { PopFor(cpu); }

    void SwitchOut(int cpu, bool requeue)
    {
        const int t = cur[size_t(cpu)];
        auto& task = tasks[size_t(t)];
        ++task.switchesOut;
        cur[size_t(cpu)] = -1;
        task.cpu = -1;
        if (requeue) {
            task.state = State::Ready;
            task.readySince = now;
            queue.push_back(t);
            // Requeue kick (sched-wake-idle); legacy waits for an idle tick.
            if (c.wakeIdle && IdleMask(cpu)) Kick(task.last, cpu);
        } else {
            task.state = State::Blocked;
        }
    }

    void Tick(int cpu)
    {
        const int t = cur[size_t(cpu)];
        if (t < 0) { Dispatch(cpu); return; }
        if (now - tasks[size_t(t)].sliceStart >= c.sliceUs && !queue.empty()) {
            SwitchOut(cpu, true);
            PopFor(cpu);
        }
    }

    void Yield(int cpu)
    {
        auto& task = tasks[size_t(cur[size_t(cpu)])];
        ++task.yields;
        ++s.yieldCalls;
        if (c.fast && queue.empty()) return; // lock-free return
        ++s.yieldLock;
        const bool peer = !queue.empty();
        if (c.fast) {
            const auto action = SchedYieldDecide(peer, false, uint32_t(queue.size()),
                                                 SchedPopCount(IdleMask(cpu)));
            if (action == SchedYieldAction::Return) return;
            if (action == SchedYieldAction::Kick) {
                if (c.wakeIdle || !(IdleMask(cpu) & PendingMask())) Kick(tasks[size_t(queue.front())].last, cpu);
                return;
            }
        } else if (!peer) {
            return;
        }
        ++s.yieldSwitches;
        SwitchOut(cpu, true);
        PopFor(cpu);
    }

    void Step(int cpu)
    {
        const int t = cur[size_t(cpu)];
        if (t < 0) { ++s.idleCpuUs; return; }
        auto& task = tasks[size_t(t)];
        ++task.runUs;
        if (task.kind == Kind::Spinner) {
            ++s.spinnerRun;
            if (now >= task.nextYield) { task.nextYield = now + c.spinYieldUs; Yield(cpu); }
            return;
        }
        ++s.workerRun;
        if (--task.workLeft <= 0) { ++s.workDone; SwitchOut(cpu, false); Dispatch(cpu); }
    }

    void WakeBurst()
    {
        // A spinner (the job-system scheduler) wakes every worker for a burst.
        for (size_t i = 0; i < tasks.size(); ++i) {
            auto& task = tasks[i];
            if (task.kind != Kind::Worker || task.state != State::Blocked) continue;
            task.workLeft = c.workUs;
            MakeReady(int(i), lastWaker, true);
        }
        lastWaker = (lastWaker + 1) % c.cpus;
    }
};

static int64_t Pct(std::vector<int64_t> v, double p)
{
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[size_t(double(v.size() - 1) * p)];
}

static Stats RunCase(const char* label, Config config, bool fast, bool wakeIdle, std::vector<Task>* tasksOut = nullptr)
{
    config.fast = fast;
    config.wakeIdle = wakeIdle;
    Machine m(config);
    const Stats s = m.Run();
    if (tasksOut) *tasksOut = m.tasks;
    std::printf("SCHED_MODEL %-26s fast=%d wake=%d yields=%llu locked=%llu switches=%llu ipis=%llu migrations=%llu "
                "wake_to_run_us p50=%lld p99=%lld max=%lld | yield_to_run_us p50=%lld p99=%lld max=%lld | work=%llu\n",
                label, fast, wakeIdle, (unsigned long long)s.yieldCalls, (unsigned long long)s.yieldLock,
                (unsigned long long)s.yieldSwitches, (unsigned long long)s.ipis, (unsigned long long)s.migrations,
                (long long)Pct(s.wakeToRun, .5), (long long)Pct(s.wakeToRun, .99),
                (long long)Pct(s.wakeToRun, 1), (long long)Pct(s.yieldToRun, .5),
                (long long)Pct(s.yieldToRun, .99), (long long)Pct(s.yieldToRun, 1),
                (unsigned long long)s.workDone);
    return s;
}

} // namespace model

static void TestModel()
{
    using namespace model;
    // BG3-like: 4 spinners, 8 workers woken in bursts, 12 CPUs.
    Config bg3;
    const Stats off = RunCase("bg3-like", bg3, false, false);
    const Stats on = RunCase("bg3-like", bg3, true, true);
    RunCase("bg3-like yield-only", bg3, true, false);
    RunCase("bg3-like wake-only", bg3, false, true);
    // Yield with nothing else runnable never switches, and the fast path
    // does not take the lock for most yields.
    assert(on.yieldSwitches == 0);
    assert(on.yieldLock * 20 < on.yieldCalls);
    assert(off.yieldSwitches > on.yieldSwitches + 1000);
    // Bounded latency with idle CPUs: woken workers and yielders run within
    // the IPI latency plus a fraction of a tick, never tens of ms.
    assert(Pct(on.wakeToRun, .99) <= 50 && Pct(on.wakeToRun, 1) <= 1000);
    assert(Pct(on.yieldToRun, 1) <= 1000);
    assert(on.migrations * 10 < off.migrations);
    assert(on.workDone >= off.workDone);

    // Idle CPU steals: a requeued task is pulled by an idle CPU after the IPI
    // latency, not at the next 1 ms tick (legacy: up to a tick).
    Config steal;
    steal.cpus = 4; steal.spinners = 0; steal.workers = 3; steal.workUs = 50; steal.burstPeriodUs = 997;
    const Stats stealOn = RunCase("steal", steal, true, true);
    assert(Pct(stealOn.wakeToRun, 1) <= steal.ipiUs);

    // Saturated: more spinners than CPUs. Yield round-robins through the
    // queue (no demotion: every spinner gets an equal share) and a waiting
    // spinner is bounded by one rotation.
    Config sat;
    sat.cpus = 2; sat.spinners = 6; sat.workers = 0; sat.durationUs = 500000;
    std::vector<Task> tasks;
    const Stats satOn = RunCase("saturated", sat, true, true, &tasks);
    assert(satOn.yieldSwitches > 1000);
    uint64_t lo = ~uint64_t{0}, hi = 0;
    for (const auto& t : tasks) { lo = std::min(lo, t.runUs); hi = std::max(hi, t.runUs); }
    assert(hi - lo <= hi / 50 + 10); // within 2%
    assert(Pct(satOn.yieldToRun, 1) <= 3 * sat.spinYieldUs * sat.spinners);
}

int main()
{
    TestTopology();
    TestSelectIdleCpu();
    TestYieldDecision();
    TestModel();
    std::puts("SCHED_CPU_SELECT_PASS");
    return 0;
}
