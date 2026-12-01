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
