#pragma once
#include "fd_table.h"
#include "record_locks.h"
namespace brook {
struct Process;
RecordLockOwner FileLockOwner(Process* process);
// flock(2): whole-file locks owned by an open file description (shared by dup
// and fork), kept in their own per-inode table: Linux flock and fcntl locks
// never conflict with each other. Owner pid 0xffff never names a process.
inline RecordLockOwner FileDescriptionLockOwner(uint64_t description) {
    return {description,RecordLockOwner::DescriptionPid};
}
// op is Linux LOCK_SH (1), LOCK_EX (2) or LOCK_UN (8), without LOCK_NB.
// 0, -11 (held by another description), -22 (bad op) or -37 (no memory).
// A conversion is atomic: on conflict the caller keeps its current lock.
int FlockApply(RecordLockTable& table,uint64_t description,int op);
// Drop the description's lock when its last reference closes.
void FileDescriptionLockRelease(RecordLockTable& table,uint64_t description);
struct FileLockCloseContext {
    RecordLockOwner owner;
    RecordLockNode* retired=nullptr;
    explicit FileLockCloseContext(Process* process):owner(FileLockOwner(process)) {}
    ~FileLockCloseContext() { RecordLockFree(retired); }
    static void Closing(const FdEntry& entry,void* context);
};
}
