SchedulerProcStats SchedulerReadProcStats()
{
    SchedulerProcStats stats;
    const uint32_t cpuCount = SmpGetCpuCount();
    for (uint32_t cpu = 0; cpu < cpuCount && cpu < SCHED_MAX_CPUS; ++cpu)
        stats.AddCpu(SchedulerContextSwitchGeneration(cpu));

    // Keep task membership, runnable state and wait tag consistent with the
    // existing ready-before-registry lock order. The hot switch path is unchanged.
    const uint64_t readyFlags = SchedLockAcquire(g_readyLock);
    const uint64_t registryFlags = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i)
        if (const Process* task = g_allProcesses[i]) stats.AddTask(*task);
    SchedLockRelease(g_allProcLock, registryFlags);
    SchedLockRelease(g_readyLock, readyFlags);
    return stats;
}
