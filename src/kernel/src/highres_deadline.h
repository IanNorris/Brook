#pragma once

#include <stddef.h>
#include <stdint.h>

namespace brook {

inline constexpr uint64_t HighresPeriodNs = 1000000;
inline constexpr uint64_t HighresNoDeadline = ~uint64_t(0);

// The observed time is the current stable clock or, on clock loss, the
// programmed IRQ time. With no active boundary the original timer is coarse.
inline constexpr bool HighresCoarseTickDue(uint64_t boundary, uint64_t observed)
{
    return !boundary || observed >= boundary;
}

// Advance from the previous periodic boundary even if delivery was delayed.
inline constexpr uint64_t HighresNextBoundary(uint64_t boundary, uint64_t now)
{
    if (now < boundary) return boundary;
    const uint64_t remainder = (now - boundary) % HighresPeriodNs;
    return now + (HighresPeriodNs - remainder);
}

inline constexpr uint32_t HighresLapicCount(uint64_t now, uint64_t target, uint32_t ticksPerMs)
{
    // All programmed events are at most one periodic interval away. Leave a
    // small programming/interrupt guard for overdue work instead of spinning.
    uint64_t delay = target > now ? target - now : 0;
    if (delay < 3000) delay = 3000;
    if (delay > HighresPeriodNs) delay = HighresPeriodNs;
    return static_cast<uint32_t>((delay * ticksPerMs + HighresPeriodNs - 1) / HighresPeriodNs);
}

// Queue operations are serialized by the scheduler's ready lock. Handle stores
// a one-based position and makes cancellation independent of queue length.
// Hardware keeps only a timestamp, never a pointer or a cached wait identity.
template<class Handle, size_t Capacity>
class HighresDeadlineQueue {
public:
    struct Entry {
        Handle* handle;
        uint64_t deadline;
    };

    uint64_t Earliest() const { return count_ ? entries_[0].deadline : HighresNoDeadline; }
    Entry First() const { return entries_[0]; } // caller observed a nonempty queue

    bool Insert(Handle* handle, uint64_t deadline)
    {
        if (count_ == Capacity || handle->position) return false;
        const auto index = count_++;
        Store(index, {handle, deadline});
        MoveUp(index);
        return true;
    }

    void Remove(Handle* handle)
    {
        const auto index = static_cast<size_t>(handle->position - 1);
        const Entry last = entries_[--count_];
        handle->position = 0;
        if (index == count_) return;
        Store(index, last);
        if (index && last.deadline < entries_[(index - 1) / 2].deadline) {
            MoveUp(index);
            return;
        }
        for (size_t current = index; current * 2 + 1 < count_;) {
            size_t child = current * 2 + 1;
            if (child + 1 < count_ && entries_[child + 1].deadline < entries_[child].deadline)
                ++child;
            if (entries_[current].deadline <= entries_[child].deadline) break;
            Swap(current, child);
            current = child;
        }
    }

private:
    void Store(size_t index, Entry entry)
    {
        entries_[index] = entry;
        entry.handle->position = index + 1;
    }

    void Swap(size_t a, size_t b)
    {
        const Entry first = entries_[a];
        Store(a, entries_[b]);
        Store(b, first);
    }

    void MoveUp(size_t index)
    {
        while (index) {
            const size_t parent = (index - 1) / 2;
            if (entries_[parent].deadline <= entries_[index].deadline) break;
            Swap(index, parent);
            index = parent;
        }
    }

    Entry entries_[Capacity]{};
    size_t count_ = 0;
};

} // namespace brook
