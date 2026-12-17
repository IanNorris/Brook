// pidfd argument rules and clone3 set_tid allocation in a pid namespace.
#undef NDEBUG
#include "pid_namespace.h"
#include "pidfd_policy.h"
#include "process.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>

using namespace brook;

namespace brook {
void* kmalloc(uint64_t size) { return std::malloc(size); }
void kfree(void* object) { std::free(object); }
UserNamespace* ProcessUserNamespaceAcquire(Process*) { return nullptr; }
}

static void ArgumentRules()
{
    assert(PidfdOpenArgumentsValid(1, 0));
    assert(PidfdOpenArgumentsValid(1, PidfdNonblock));
    assert(PidfdOpenArgumentsValid(1, PidfdThread | PidfdNonblock));
    assert(!PidfdOpenArgumentsValid(0, 0) && !PidfdOpenArgumentsValid(-5, 0));
    assert(!PidfdOpenArgumentsValid(1, 1) && !PidfdOpenArgumentsValid(1, 0x80000)); // no O_CLOEXEC: implied
    // Own group: anything. Another group: user-queued codes only.
    assert(PidfdSiginfoAllowed(0, true) && PidfdSiginfoAllowed(-6, true));
    assert(!PidfdSiginfoAllowed(0, false));   // SI_USER
    assert(!PidfdSiginfoAllowed(1, false));   // a kernel-generated code
    assert(!PidfdSiginfoAllowed(-6, false));  // SI_TKILL
    assert(PidfdSiginfoAllowed(-1, false));   // SI_QUEUE
    assert(PidfdSiginfoAllowed(-2, false));   // SI_TIMER-style negative codes are user queued
}

static void SetTid()
{
    Process outer{}, init{}, first{}, second{}, third{}, tooDeep{};
    outer.pid = outer.tgid = 900;
    init.pid = init.tgid = 902;
    first.pid = first.tgid = 903;
    second.pid = second.tgid = 904;
    third.pid = third.tgid = 905;
    tooDeep.pid = tooDeep.tgid = 906;
    assert(ProcessPidUnshare(&outer) == 0);

    // The namespace init asks for id 1, as it would get anyway.
    const uint32_t one[] = {1};
    assert(ProcessPidPrepareChild(&init, &outer, false, one, 1) == 0);
    assert(ProcessPidPublish(&init));
    const auto* view = ProcessPidView(&init);
    assert(ProcessVisibleTid(&init, view) == 1);

    // A chosen id, and then the same id again is taken.
    const uint32_t forty[] = {40};
    assert(ProcessPidPrepareChild(&first, &init, false, forty, 1) == 0);
    assert(ProcessPidPublish(&first) && ProcessVisibleTid(&first, view) == 40);
    assert(ProcessPidPrepareChild(&second, &init, false, forty, 1) == -17); // EEXIST
    assert(ProcessPidView(&second) == nullptr);                              // nothing leaked
    // Invalid ids never allocate.
    const uint32_t zero[] = {0}, huge[] = {PidNamespaceIdLimit};
    assert(ProcessPidPrepareChild(&second, &init, false, zero, 1) == -17);
    assert(ProcessPidPrepareChild(&second, &init, false, huge, 1) == -17);
    // An entry for the root namespace cannot be honoured: its ids are global.
    const uint32_t two[] = {7, 8};
    assert(ProcessPidPrepareChild(&tooDeep, &init, false, two, 2) == -22);
    // Ordinary births still work and skip the id that was claimed.
    assert(ProcessPidPrepareChild(&third, &init, false) == 0);
    assert(ProcessPidPublish(&third) && ProcessVisibleTid(&third, view) == 2);

    ProcessPidRelease(&third);
    ProcessPidRelease(&first);
    ProcessPidRelease(&init);
    ProcessPidRelease(&outer);
}

int main()
{
    ArgumentRules();
    SetTid();
    std::puts("PIDFD_POLICY_PASS");
}
