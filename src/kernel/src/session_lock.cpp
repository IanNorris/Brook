#include "session_lock.h"
#include "apic.h"
#include "compositor.h"
#include "input.h"
#include "kprintf.h"
#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"
#include "monocypher.h"
#include "process.h"
#include "scheduler.h"
#include "spinlock.h"
#include "system_notification.h"
#include "vfs.h"

namespace brook {
namespace {
SpinLock lock;
bool enabled, locked, operatorUnlock, verificationWorker;
uint64_t inputCutoff, captureEpoch, revision, generation;
LockRecord record;
LockCredential credential = LockCredential::Absent;
LockResult result;
LockRetry retry;
uint8_t entry[LockPasswordMax], pending[LockPasswordMax];
uint32_t entered, pendingSize;
bool entryTooLong;
uint64_t pendingGeneration;

void ClearEntry()
{
    crypto_wipe(entry, sizeof(entry));
    entered = 0;
    entryTooLong = false;
}

void Changed()
{
    __atomic_add_fetch(&revision, 1, __ATOMIC_RELAXED);
}

// Runs at normal thread priority with no display, user-copy or fs locks held.
void Verify(void*)
{
    uint8_t password[LockPasswordMax];
    SpinLockAcquire(&lock);
    const uint32_t length = pendingSize;
    const uint64_t forGeneration = pendingGeneration;
    __builtin_memcpy(password, pending, sizeof(password));
    crypto_wipe(pending, sizeof(pending));
    pendingSize = 0;
    SpinLockRelease(&lock);

    constexpr uint32_t pages = LockWorkKiB / 4;
    const auto work = VmmAllocPages(pages, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Heap, KernelPid);
    const bool match = work && LockVerifyPassword(record, password, length,
                                                   reinterpret_cast<void*>(work.raw()));
    crypto_wipe(password, sizeof(password));
    if (work) {
        // The vendored implementation also wipes its workspace; retain the
        // explicit erase so early returns leave no password-derived data.
        crypto_wipe(reinterpret_cast<void*>(work.raw()), LockWorkKiB * 1024u);
        VmmFreePages(work, pages);
    }

    SpinLockAcquire(&lock);
    verificationWorker = false;
    if (locked && forGeneration == generation) {
        result = !work ? LockResult::Unavailable : match ? LockResult::Verified : LockResult::Incorrect;
        if (!match) retry.Failed(ApicTickCount());
        Changed();
    } else if (locked && result == LockResult::Unavailable) {
        result = LockResult::Idle;
        Changed();
    }
    SpinLockRelease(&lock);
    CompositorWake();
}
} // namespace

void SessionLockConfigure()
{
    static constexpr char path[] = "/etc/session-lock.argon2";
    VnodeStat st{};
    if (VfsStatPath("/etc/session-lock", &st) || st.isDir) return;
    enabled = true;
    const int status = VfsLstatPath(path, &st);
    if (status == -2) return; // ENOENT: intentionally passwordless.
    credential = LockCredential::Invalid;
    if (status || st.isDir || st.isSymlink || st.uid || st.size != sizeof(record)) return;
    if (auto* vnode = VfsOpen(path, VFS_O_STREAM)) {
        uint64_t offset = 0;
        if (VfsRead(vnode, &record, sizeof(record), &offset) == sizeof(record) && LockRecordValid(record))
            credential = LockCredential::Password;
        VfsRelease(vnode);
    }
}

bool SessionLockEnabled() { return enabled; }
bool SessionLocked() { return __atomic_load_n(&locked, __ATOMIC_ACQUIRE); }
uint64_t SessionLockInputCutoff() { return __atomic_load_n(&inputCutoff, __ATOMIC_ACQUIRE); }
uint64_t SessionLockCaptureEpoch() { return __atomic_load_n(&captureEpoch, __ATOMIC_ACQUIRE); }

bool SessionLockBegin()
{
    if (!enabled) return false;
    SpinLockAcquire(&lock);
    if (!locked) {
        ClearEntry();
        result = verificationWorker ? LockResult::Unavailable : LockResult::Idle;
        operatorUnlock = false;
        ++generation;
        __atomic_store_n(&inputCutoff, InputLatestSequence(), __ATOMIC_RELEASE);
        __atomic_store_n(&locked, true, __ATOMIC_RELEASE);
        __atomic_add_fetch(&captureEpoch, 1, __ATOMIC_ACQ_REL);
        Changed();
    }
    SpinLockRelease(&lock);
    CompositorWake();
    return true;
}

SessionLockView SessionLockRead()
{
    SpinLockAcquire(&lock);
    const uint64_t now=ApicTickCount();
    const auto retryMs=retry.Ready(now)?0u:uint32_t(retry.until-now);
    const SessionLockView view{credential,result,entered,retryMs,revision,locked};
    SpinLockRelease(&lock);
    return view;
}

bool SessionLockOperatorUnlock()
{
    SpinLockAcquire(&lock);
    const bool accepted = locked;
    if (accepted) operatorUnlock = true;
    SpinLockRelease(&lock);
    if (accepted) CompositorWake();
    return accepted;
}

void SessionLockTick()
{
    bool fromBridge = false, released = false;
    SpinLockAcquire(&lock);
    if (locked && (operatorUnlock || result == LockResult::Verified)) {
        fromBridge = operatorUnlock;
        operatorUnlock = false;
        ClearEntry();
        crypto_wipe(pending, sizeof(pending));
        pendingSize = 0;
        retry = {};
        result = LockResult::Idle;
        ++generation;
        __atomic_store_n(&inputCutoff, InputLatestSequence(), __ATOMIC_RELEASE);
        __atomic_add_fetch(&captureEpoch, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&locked, false, __ATOMIC_RELEASE);
        released = true;
        Changed();
    }
    SpinLockRelease(&lock);
    if (fromBridge) {
        KPrintf("session-lock: unlocked by authenticated debug bridge operator\n");
        const SystemNotice notice{0x4c434b55u, SystemNoticeSeverity::Info,
            {0, 0, "Brook", "Unlocked by debug bridge", "", {}}, nullptr, 5000};
        SystemNoticePublish(notice);
    }
    if (released) CompositorMarkDirty();
}

void SessionLockSeatEvent(const InputEvent& event, bool local)
{
    if (!local || event.sequence <= SessionLockInputCutoff()) return;
    const bool key = event.type == InputEventType::KeyPress;
    const bool click = event.type == InputEventType::MouseButtonDown && event.scanCode == 0;
    if (!key && !click) return;
    bool start = false;
    SpinLockAcquire(&lock);
    if (locked && credential == LockCredential::Absent) {
        if (click || event.scanCode == 0x1c) result = LockResult::Verified;
    } else if (locked && credential == LockCredential::Password && key && !verificationWorker &&
               retry.Ready(ApicTickCount()) && result != LockResult::Verified) {
        const auto byte = uint8_t(event.ascii);
        if (event.scanCode == 0x1c && entryTooLong) {
            ClearEntry();
            result = LockResult::Incorrect;
            retry.Failed(ApicTickCount());
        } else if (event.scanCode == 0x1c && entered) {
            pendingSize = entered;
            pendingGeneration = generation;
            __builtin_memcpy(pending, entry, entered);
            ClearEntry();
            verificationWorker = true;
            result = LockResult::Checking;
            start = true;
        } else if (event.scanCode == 0x01) ClearEntry();
        else if (event.scanCode == 0x0e && entered) entry[--entered] = 0;
        else if (byte >= 32 && byte <= 126) {
            if (entered < sizeof(entry) && !entryTooLong) entry[entered++] = byte;
            else entryTooLong = true;
        }
        if (!start && entered) result = LockResult::Idle;
    }
    Changed();
    SpinLockRelease(&lock);
    if (!start) return;
    if (auto* task = KernelThreadCreate("lock_verify", Verify, nullptr, 2)) SchedulerAddProcess(task);
    else {
        SpinLockAcquire(&lock);
        verificationWorker = false;
        crypto_wipe(pending, sizeof(pending));
        pendingSize = 0;
        result = LockResult::Unavailable;
        retry.Failed(ApicTickCount());
        Changed();
        SpinLockRelease(&lock);
    }
}
} // namespace brook
