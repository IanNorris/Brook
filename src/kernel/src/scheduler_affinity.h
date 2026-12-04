#pragma once
#include <stdint.h>

namespace brook {

constexpr uint64_t SchedulerCpuBit(uint32_t cpu)
{
    return cpu < 64 ? uint64_t{1} << cpu : 0;
}

// Boot admits dense logical CPU IDs. Brook has no runtime CPU hotplug.
constexpr uint64_t SchedulerCpuMaskForCount(uint32_t count)
{
    return count >= 64 ? ~uint64_t{0} : SchedulerCpuBit(count) - 1;
}

constexpr uint64_t SchedulerTaskCpuMask(int32_t kernelPin, uint64_t userMask)
{
    const uint64_t allowed = userMask ? userMask : ~uint64_t{0};
    return kernelPin < 0 ? allowed : allowed & SchedulerCpuBit(uint32_t(kernelPin));
}

// CPU-local idle tasks are scheduler infrastructure. All other tasks honor
// the user mask (zero internally means unrestricted) and any kernel pin.
constexpr bool SchedulerCpuEligible(uint32_t pid, int32_t kernelPin, uint32_t cpu,
                                    uint64_t userMask = 0)
{
    return pid == 0 || (SchedulerTaskCpuMask(kernelPin, userMask) & SchedulerCpuBit(cpu));
}

constexpr bool SchedulerAffinityGetSizeValid(uint32_t length)
{
    return length >= sizeof(uint64_t) && length % sizeof(uint64_t) == 0;
}

constexpr uint32_t SchedulerAffinitySetCopySize(uint32_t length)
{
    return length < sizeof(uint64_t) ? length : sizeof(uint64_t);
}

} // namespace brook
