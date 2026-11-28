#pragma once

#include <stdint.h>

namespace brook {

enum UserSchedPolicy : uint8_t {
    UserSchedOther = 0, UserSchedFifo = 1, UserSchedRr = 2,
    UserSchedBatch = 3, UserSchedIdle = 5,
};

struct UserSchedConfig {
    uint8_t policy, priority;
    int8_t nice;
    bool resetOnFork;
};

constexpr uint32_t UserSchedPack(UserSchedConfig config)
{
    return config.policy | (uint32_t(config.priority) << 8) |
           (uint32_t(uint8_t(config.nice)) << 16) | (uint32_t(config.resetOnFork) << 24);
}

constexpr UserSchedConfig UserSchedUnpack(uint32_t word)
{
    return {uint8_t(word), uint8_t(word >> 8), int8_t(word >> 16), bool(word >> 24)};
}

constexpr bool UserSchedRealtime(uint8_t policy)
{
    return policy == UserSchedFifo || policy == UserSchedRr;
}

constexpr bool UserSchedValidPolicy(uint32_t policy)
{
    return policy == UserSchedOther || policy == UserSchedFifo || policy == UserSchedRr ||
           policy == UserSchedBatch || policy == UserSchedIdle;
}

constexpr bool UserSchedValid(UserSchedConfig config)
{
    return UserSchedValidPolicy(config.policy) &&
           (UserSchedRealtime(config.policy) ? config.priority > 0 && config.priority <= 99 : config.priority == 0);
}

constexpr int8_t UserSchedClampNice(int32_t nice)
{
    return nice < -20 ? -20 : nice > 19 ? 19 : static_cast<int8_t>(nice);
}

constexpr uint32_t UserSchedWeight(int8_t nice)
{
    constexpr uint32_t weights[] = {
        88761,71755,56483,46273,36291,29154,23254,18705,14949,11916,
        9548,7620,6100,4904,3906,3121,2501,1991,1586,1277,
        1024,820,655,526,423,335,272,215,172,137,
        110,87,70,56,45,36,29,23,18,15,
    };
    return weights[UserSchedClampNice(nice) + 20];
}

constexpr uint64_t UserSchedFairCharge(uint64_t service, UserSchedConfig config)
{
    uint64_t result = service * 1024 / UserSchedWeight(config.nice);
    // BATCH is still in the fair pool. Penalize its service instead of
    // permanently starving it as long as an ordinary thread is runnable.
    return config.policy == UserSchedBatch ? result * 2 : result;
}

constexpr int UserSchedAdmitNice(int8_t current, int8_t requested,
                                bool owner, bool capable, uint64_t limit)
{
    if (!owner && !capable) return -1;
    if (requested < current && !capable && limit < uint64_t(20 - requested)) return -13;
    return 0;
}

constexpr int UserSchedAdmitPolicy(UserSchedConfig current, UserSchedConfig requested,
                                  bool owner, bool capable, uint64_t niceLimit, uint64_t rtLimit)
{
    if (!UserSchedValid(requested)) return -22;
    if (capable) return 0;
    if (!owner || (current.resetOnFork && !requested.resetOnFork)) return -1;
    if (current.policy == UserSchedIdle && requested.policy != UserSchedIdle &&
        niceLimit < uint64_t(20 - current.nice)) return -1;
    if (UserSchedRealtime(requested.policy)) {
        if ((!rtLimit && requested.policy != current.policy) ||
            (requested.priority > current.priority && requested.priority > rtLimit)) return -1;
    } else if (UserSchedAdmitNice(current.nice, requested.nice, owner, false, niceLimit)) {
        return -1;
    }
    return 0;
}

constexpr UserSchedConfig UserSchedForkConfig(UserSchedConfig config)
{
    if (!config.resetOnFork) return config;
    if (UserSchedRealtime(config.policy)) {
        config.policy = UserSchedOther;
        config.priority = 0;
        config.nice = 0;
    } else if (config.nice < 0) {
        config.nice = 0;
    }
    config.resetOnFork = false;
    return config;
}

constexpr uint64_t UserSchedRrNs = 100000000;
constexpr uint64_t UserSchedFairQuantumNs = 4000000;

struct UserSchedRtBudget {
    static constexpr uint64_t PeriodNs = 1000000000;
    static constexpr uint64_t RuntimeNs = 950000000;
    // Give a contended PI owner extra time to release its lock, and keep
    // a slot for fair work even if the owner never releases the lock.
    static constexpr uint64_t InheritedRuntimeNs = 980000000;
    uint64_t period = 0, charged = 0;

    void Advance(uint64_t now)
    {
        if (now / PeriodNs > period) {
            period = now / PeriodNs;
            charged = 0;
        }
    }

    void Charge(uint64_t now, uint64_t service, bool inherited = false)
    {
        Advance(now);
        // Only the portion of this sampled interval that can belong to
        // the current window contributes. Service already excludes steal.
        uint64_t elapsed = now % PeriodNs;
        if (service > elapsed) service = elapsed;
        const auto limit = inherited ? InheritedRuntimeNs : RuntimeNs;
        if (charged >= limit) return;
        if (service > limit - charged) service = limit - charged;
        charged += service;
    }

    bool Exhausted(bool inherited = false) const
    {
        return charged >= (inherited ? InheritedRuntimeNs : RuntimeNs);
    }
};

} // namespace brook
