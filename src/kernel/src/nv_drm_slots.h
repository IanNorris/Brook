#pragma once
// renderD130 backend slot tables (nv_gsp_live.cpp: VAS and GR channel slots) and the RM
// stale-client recovery. Header-only so the host test can drive them from several threads.
//
// 27 Nov (W3/Proton, Steam helpers): NvdVasCreate picked the first slot with !used and only
// set used after the RM calls, without a lock. Two processes creating a Vulkan device at once
// took the same slot; the second reset the slot (`v = Vas{}`), wiping the first's tracked RM
// objects, and its own RM_ALLOC client failed with NV_ERR_INSERT_DUPLICATE_NAME. The first's
// client was then never freed ("VAS 2 free: 0 objects"), so every later create in that slot
// (handle base kClientBase + slot * 0x400) failed with 0x19 for the rest of the boot.
#include <stdint.h>

namespace brook {
namespace nvdrm {

constexpr uint32_t kRmErrInsertDuplicateName = 0x19;   // NV_ERR_INSERT_DUPLICATE_NAME

// Free -> Reserved (a create in flight owns the slot exclusively) -> Live -> Free.
// A slot is only reset by the thread that reserved it, and only while it is not live.
template <uint32_t N>
struct SlotTable {
    enum : uint8_t { kFree = 0, kReserved = 1, kLive = 2 };
    uint8_t state[N] = {};
    bool Reserve(uint32_t* out) {
        for (uint32_t i = 0; i < N; ++i) {
            uint8_t expected = kFree;
            if (__atomic_compare_exchange_n(&state[i], &expected, uint8_t(kReserved), false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_RELAXED)) {
                *out = i;
                return true;
            }
        }
        return false;
    }
    void Publish(uint32_t i) { if (i < N) __atomic_store_n(&state[i], uint8_t(kLive), __ATOMIC_RELEASE); }
    void Release(uint32_t i) { if (i < N) __atomic_store_n(&state[i], uint8_t(kFree), __ATOMIC_RELEASE); }
    bool Live(uint32_t i) const { return i < N && __atomic_load_n(&state[i], __ATOMIC_ACQUIRE) == kLive; }
    bool Reserved(uint32_t i) const { return i < N && __atomic_load_n(&state[i], __ATOMIC_ACQUIRE) == kReserved; }
};

// Scalar render-channel identity at the time Brook dequeues an RM event.
// RM's R570 RC payload does not carry a lifetime identifier. This only
// protects the software deferral between dequeuing that event and marking it.
template <uint32_t N>
class RcChannelLifetimes {
    static constexpr uint64_t kArmed = 1, kDead = 2, kFlags = kArmed | kDead;
    uint64_t words[N]{};

    uint64_t Read(uint32_t slot) const
    {
        return __atomic_load_n(&words[slot], __ATOMIC_ACQUIRE);
    }

public:
    struct Ticket { uint32_t slot; uint64_t generation; };

    // These transitions have a single writer, the SlotTable owner. Only
    // Apply races it, and Apply cannot change the generation.
    bool Begin(uint32_t slot)
    {
        const uint64_t generation = Read(slot) & ~kFlags;
        if (generation > ~uint64_t{0} - (kFlags + 1)) return false;
        __atomic_store_n(&words[slot], generation + kFlags + 1, __ATOMIC_RELEASE);
        return true;
    }

    void ArmForSchedule(uint32_t slot)
    {
        __atomic_fetch_or(&words[slot], kArmed, __ATOMIC_RELEASE);
    }

    void End(uint32_t slot)
    {
        __atomic_fetch_and(&words[slot], ~kArmed, __ATOMIC_RELEASE);
    }

    void MarkLocalFailure(uint32_t slot)
    {
        __atomic_fetch_or(&words[slot], kDead, __ATOMIC_RELEASE);
    }

    bool Dead(uint32_t slot) const { return (Read(slot) & kDead) != 0; }

    Ticket CaptureRmRc(const uint8_t* payload, uint32_t bytes, uint32_t firstChid,
                       uint32_t grRunlistCopyEngine) const
    {
        // NVIDIA R570 rpc_rc_triggered_v17_02. The optional journal follows
        // the 48-byte fixed header. This target is little-endian x86-64.
        if (!payload || bytes < 48) return {};
        const auto read = [&](uint32_t offset) {
            uint32_t value;
            __builtin_memcpy(&value, payload + offset, sizeof(value));
            return value;
        };
        const uint32_t engine = read(0), chid = read(4), gfid = read(8);
        constexpr uint32_t gr0 = 1, copy0 = 9, copy9 = 18;
        const bool grCopy = engine >= copy0 && engine <= copy9 && engine == grRunlistCopyEngine;
        if (gfid != 0 || (engine != gr0 && !grCopy) || chid < firstChid ||
            chid - firstChid >= N) return {};
        const uint32_t slot = chid - firstChid;
        const uint64_t current = Read(slot);
        if (!(current & kArmed)) return {};
        return {slot, current & ~kFlags};
    }

    bool Apply(Ticket ticket)
    {
        if (!ticket.generation || (ticket.generation & kFlags) || ticket.slot >= N) return false;
        uint64_t expected = ticket.generation | kArmed;
        const uint64_t marked = expected | kDead;
        if (__atomic_compare_exchange_n(&words[ticket.slot], &expected, marked, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
        return expected == marked;   // duplicate for the same armed lifetime
    }
};

// open() allocates the RM client and its objects; on failure close() frees what open tracked.
// If the client allocation itself failed as a duplicate (is_stale_client()), a client with this
// handle survived an earlier owner: free_stale() frees it (RM frees its whole object tree) and
// the open is retried once.
template <class Open, class IsStaleClient, class Close, class FreeStale>
bool OpenRecoveringStaleClient(Open open, IsStaleClient is_stale_client, Close close, FreeStale free_stale,
                               bool* recovered = nullptr) {
    if (recovered) *recovered = false;
    if (open()) return true;
    const bool stale = is_stale_client();
    close();
    if (!stale || !free_stale()) return false;
    if (recovered) *recovered = true;
    if (open()) return true;
    close();
    return false;
}

}  // namespace nvdrm
}  // namespace brook
