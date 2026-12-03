#pragma once
#include <stdint.h>

namespace brook {

// The reader supplies an already pinned/synchronized task registry view.
struct SchedulerProcStats {
    uint64_t contextSwitches = 0;
    uint32_t runnable = 0;
    uint32_t ioBlocked = 0;

    void AddCpu(uint64_t generation)
    {
        // A started CPU's first commit enters its first task from a discardable
        // bootstrap context. It does not switch between scheduled tasks.
        const uint64_t taskSwitches = generation ? generation - 1 : 0;
        if (__builtin_add_overflow(contextSwitches, taskSwitches, &contextSwitches))
            contextSwitches = ~uint64_t{0};
    }

    template <class Task> void AddTask(const Task& task)
    {
        if (!task.pid) return; // Idle isn't part of Linux nr_running().
        using State = decltype(task.state);
        if (task.state == State::Ready || task.state == State::Running)
            ++runnable;
        else if (task.state == State::Blocked && task.waitingForBlockIo)
            ++ioBlocked;
    }
};

} // namespace brook
