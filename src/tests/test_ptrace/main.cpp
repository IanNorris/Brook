// ptrace(2) on a kernel that permits no tracing: the real handler over fake
// tasks. The spec is Linux kernel/ptrace.c with Yama ptrace_scope=3.
#include "../../kernel/src/syscall_ptrace.cpp"
#include <cstdio>
#include <initializer_list>

namespace {
unsigned failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "PTRACE FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)
brook::Process* g_tasks[4];
brook::Process* g_self;
unsigned g_lookups, g_regionDepth;
}

namespace brook {
Process* ProcessCurrent() { return g_self; }
const PidNamespace* ProcessPidView(const Process* p) { return p->pidNamespaceIds.Active(); }
Process* SchedulerFindVisibleProcessReference(const PidNamespace* view, uint32_t pid)
{
    ++g_lookups;
    for (auto* t : g_tasks) if (t && t->pidNamespaceIds.VisibleTid(view, t->pid) == pid) { ++t->refCount; return t; }
    return nullptr;
}
void SchedulerKernelRegionEnter(Process*) { ++g_regionDepth; }
void SchedulerKernelRegionLeave(Process*) { --g_regionDepth; }
}

int main()
{
    using namespace brook;
    static Process tasks[3] = {};
    for (unsigned i = 0; i < 3; ++i) {
        tasks[i].magic = PROCESS_MAGIC; tasks[i].pid = tasks[i].tgid = uint16_t(20 + i);
        tasks[i].refCount = 1; g_tasks[i] = &tasks[i];
    }
    g_self = &tasks[0];
    constexpr uint64_t traceMe = 0, peekData = 2, cont = 7, attach = 16, getRegs = 12, seize = 0x4206, interrupt = 0x4207;

    // TRACEME: refused without a lookup, whatever pid says.
    CHECK(sys_ptrace(traceMe, 0, 0, 0, 0, 0) == -EPERM);
    CHECK(sys_ptrace(traceMe, 999, 0, 0, 0, 0) == -EPERM);
    CHECK(g_lookups == 0);
    // ATTACH/SEIZE on a live task (wineserver suspend_for_ptrace): EPERM, never
    // ESRCH, which wineserver reads as "the thread died".
    CHECK(sys_ptrace(attach, 21, 0, 0, 0, 0) == -EPERM);
    CHECK(sys_ptrace(seize, 22, 0, 0, 0, 0) == -EPERM);
    CHECK(sys_ptrace(attach, 20, 0, 0, 0, 0) == -EPERM);  // self: EPERM on Linux too
    CHECK(sys_ptrace(attach | (1ull << 32), 21, 0, 0, 0, 0) == -EPERM); // request is int-sized
    // A task that does not exist: ESRCH.
    CHECK(sys_ptrace(attach, 77, 0, 0, 0, 0) == -ESRCH);
    CHECK(sys_ptrace(seize, 0, 0, 0, 0, 0) == -ESRCH);
    CHECK(sys_ptrace(attach, uint64_t(-1), 0, 0, 0, 0) == -ESRCH);
    // Nothing is ever a tracee, so every other request fails the attach check.
    for (uint64_t request : {peekData, cont, getRegs, interrupt, uint64_t(0x7777)}) {
        CHECK(sys_ptrace(request, 21, 0, 0, 0, 0) == -ESRCH);
        CHECK(sys_ptrace(request, 77, 0, 0, 0, 0) == -ESRCH);
    }
    // References and kernel regions are balanced.
    for (auto& t : tasks) CHECK(t.refCount == 1);
    CHECK(g_regionDepth == 0);
    // No current task.
    g_self = nullptr;
    CHECK(sys_ptrace(attach, 21, 0, 0, 0, 0) == -ESRCH);

    if (failures) { std::fprintf(stderr, "PTRACE: %u failure(s)\n", failures); return 1; }
    std::puts("PTRACE PASS traceme/attach/seize/self/missing/non-tracee/refs");
    return 0;
}
