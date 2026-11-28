// Included after CPU eligibility and PI dispatch, under the scheduler ready lock.
static bool UserActualDonationLocked(const Process* task)
{
    const auto& donation = g_piDispatch[task->pid];
    return donation.incarnation == task->incarnation &&
           donation.rank < SchedulerUserPiRank(task);
}

static uint8_t UserDispatchRankLocked(uint32_t cpu, const Process* task)
{
    const bool donated = UserActualDonationLocked(task);
    const auto effective = PiEffectiveRankLocked(task);
    const bool donationAllowed = effective >= 100 || !g_userRtBudgets[cpu].Exhausted(true);
    const uint8_t rank = donationAllowed ? effective : SchedulerUserPiRank(task);
    if (rank < 100) return rank;
    if (rank == 191) return 191;
    if (donated && donationAllowed) return 100;
    return 101; // weighted ordinary and batch pool
}

static bool UserThrottledLocked(uint32_t cpu, const Process* task)
{
    return UserSchedRealtime(SchedulerGetUserPolicy(task).policy) &&
           g_userRtBudgets[cpu].Exhausted(UserActualDonationLocked(task));
}

static uint16_t UserPickLocked(uint32_t cpu)
{
    const auto now = RuntimeNow(cpu);
    if (now.valid) g_userRtBudgets[cpu].Advance(now.wallNs);
    Process* best = nullptr;
    uint8_t bestRank = 255;
    uint64_t bestVruntime = 0;
    for (unsigned word = 0; word < sizeof(g_userReady) / sizeof(g_userReady[0]); ++word) {
        for (uint64_t bits = g_userReady[word]; bits; bits &= bits - 1) {
            const unsigned pid = word * 64 + __builtin_ctzll(bits);
            auto* task = g_pidToProcess[pid];
            // Ignore stale membership and leave the existing dequeue paths
            // responsible for removing it. Match the dispatch guards.
            if (!task || reinterpret_cast<uint64_t>(task) < 0xFFFFC08000000000ULL ||
                (reinterpret_cast<uint64_t>(task) & 7) || task->magic != PROCESS_MAGIC ||
                task->state != ProcessState::Ready ||
                __atomic_load_n(&task->runningOnCpu, __ATOMIC_ACQUIRE) != -1 ||
                !ProcessCanRunOnCpu(task, cpu) || UserThrottledLocked(cpu, task)) continue;
#ifdef BROOK_SCHED_START_TEST_HOOKS
            if (!StartTestEligible(task, cpu)) continue;
#endif
            const auto rank = UserDispatchRankLocked(cpu, task);
            const uint64_t vruntime = rank >= 101 ? task->userSchedVruntime : 0;
            if (!best || rank < bestRank ||
                (rank == bestRank && (vruntime < bestVruntime ||
                 (vruntime == bestVruntime && task->userSchedOrder < best->userSchedOrder)))) {
                best = task;
                bestRank = rank;
                bestVruntime = vruntime;
            }
        }
    }
    return best ? best->pid : SCHED_PID_NONE;
}

static bool UserShouldPreemptLocked(uint32_t cpu, Process* current,
                                    bool& rotate, bool& throttled)
{
    RuntimeChargeLocked(cpu, RuntimeNow(cpu));
    const auto pid = UserPickLocked(cpu);
    throttled = UserThrottledLocked(cpu, current);
    if (throttled || current->state == ProcessState::Stopped) return true;
    const auto config = SchedulerGetUserPolicy(current);
    const auto service = current->userSchedService;
    const auto currentRank = UserDispatchRankLocked(cpu, current);
    if (pid == SCHED_PID_NONE) {
        // Advance the sleep floor even if this is the only fair task.
        if (currentRank == 101 && current->userSchedVruntime > g_userFairFloor)
            g_userFairFloor = current->userSchedVruntime;
        if (config.policy == UserSchedRr && service >= UserSchedRrNs)
            current->userSchedService %= UserSchedRrNs;
        return false;
    }
    const auto* peer = g_pidToProcess[pid];
    const auto peerRank = UserDispatchRankLocked(cpu, peer);
    if (peerRank < currentRank) return true;
    if (peerRank > currentRank) return false;

    if (currentRank < 100) {
        rotate = config.policy == UserSchedRr && service >= UserSchedRrNs;
        return rotate;
    }
    if (currentRank == 100) {
        // A live fair-class donation takes precedence over undonated
        // peers. Equal donated owners still rotate.
        rotate = service >= UserSchedFairQuantumNs;
        return rotate;
    }
    const auto minimum = current->userSchedVruntime < peer->userSchedVruntime ?
        current->userSchedVruntime : peer->userSchedVruntime;
    if (currentRank == 101 && minimum > g_userFairFloor) g_userFairFloor = minimum;
    rotate = service >= UserSchedFairQuantumNs && peer->userSchedVruntime <= current->userSchedVruntime;
    return rotate;
}
