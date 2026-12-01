#include "user_sched_policy.h"
#include <cassert>
#include <cstdio>

using namespace brook;

static void TestWeights()
{
    assert(UserSchedClampNice(-100) == -20 && UserSchedClampNice(100) == 19);
    assert(UserSchedWeight(-20) == 88761 && UserSchedWeight(0) == 1024 &&
           UserSchedWeight(19) == 15);
    for (int nice = -20; nice < 19; ++nice)
        assert(UserSchedWeight(nice) > UserSchedWeight(nice + 1));
    assert(UserSchedFairCharge(1000000, {UserSchedOther, 0, 0, false}) == 1000000);
    assert(UserSchedFairCharge(1000000, {UserSchedBatch, 0, 0, false}) == 2000000);
}

static void TestPermissionAndInheritance()
{
    const UserSchedConfig normal{UserSchedOther, 0, 0, false};
    const UserSchedConfig fifo{UserSchedFifo, 8, -2, true};
    const UserSchedConfig idle{UserSchedIdle, 0, 4, false};
    assert(UserSchedPack(UserSchedUnpack(UserSchedPack(fifo))) == UserSchedPack(fifo));
    assert(UserSchedAdmitNice(0, 10, false, false, 40) == -1);
    assert(UserSchedAdmitNice(0, 10, true, false, 0) == 0);
    assert(UserSchedAdmitNice(0, -2, true, false, 21) == -13);
    assert(UserSchedAdmitNice(0, -2, true, false, 22) == 0);
    assert(UserSchedAdmitNice(0, -20, false, true, 0) == 0);
    assert(UserSchedAdmitPolicy(normal, fifo, true, false, 0, 7) == -1);
    assert(UserSchedAdmitPolicy(normal, fifo, true, false, 0, 8) == 0);
    assert(UserSchedAdmitPolicy(normal, fifo, false, false, 0, 99) == -1);
    assert(UserSchedAdmitPolicy(normal, fifo, false, true, 0, 0) == 0);
    assert(UserSchedAdmitPolicy(fifo, normal, true, false, 0, 99) == -1);
    assert(UserSchedAdmitPolicy(idle, normal, true, false, 19, 0) == -1);
    assert(UserSchedAdmitPolicy(idle, normal, true, false, 20, 0) == 0);
    assert(UserSchedAdmitPolicy(normal, {UserSchedFifo, 0, 0, false}, true, true, 0, 0) == -22);
    assert(UserSchedPack(UserSchedForkConfig(fifo)) == UserSchedPack(normal));
    assert(UserSchedPack(UserSchedForkConfig(idle)) == UserSchedPack(idle));
}

static void TestBudget()
{
    UserSchedRtBudget budget;
    budget.Charge(940000000, 940000000);
    assert(!budget.Exhausted());
    budget.Charge(951000000, 11000000);
    assert(budget.Exhausted() && !budget.Exhausted(true));
    budget.Charge(979000000, 28000000, true);
    assert(budget.Exhausted() && !budget.Exhausted(true));
    budget.Charge(991000000, 12000000, true);
    assert(budget.Exhausted(true));
    budget.Advance(1000000000);
    assert(!budget.Exhausted() && budget.charged == 0);
    budget.Charge(1002000000, 8000000);
    assert(budget.charged == 2000000);
    budget.Advance(3000000000);
    assert(budget.charged == 0);
}

int main()
{
    TestWeights();
    TestPermissionAndInheritance();
    TestBudget();
    std::puts("user scheduler policy: PASS");
}
