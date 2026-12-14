#pragma once
#include <stdint.h>
#include <stddef.h>
#include "sysv_sem.h"
namespace brook {
struct Process;
struct IpcNamespace;
// Linux x86-64 shmid64_ds.
struct SysvShmDs {
    SysvIpcPerm permission;
    uint64_t segmentSize;
    int64_t attachTime, detachTime, changeTime;
    int32_t creatorPid, lastPid;
    uint64_t attachCount, unused[2];
};
static_assert(sizeof(SysvShmDs)==112);
static_assert(offsetof(SysvShmDs,attachCount)==88);
// Linux x86-64 shminfo64 (IPC_INFO) and shm_info (SHM_INFO).
struct SysvShmInfo { uint64_t maxBytes, minBytes, maxSegments, maxPerProcess, maxPages, unused[4]; };
struct SysvShmUsage { int32_t usedIds, padding; uint64_t totalPages, residentPages, swapPages, swapAttempts, swapSuccesses; };
static_assert(sizeof(SysvShmInfo)==72 && sizeof(SysvShmUsage)==48);
int SysvShmGet(Process*, int32_t key, uint64_t size, int flags);
// Maps the segment into the caller's address space; returns the address or -errno.
int64_t SysvShmAttach(Process*, int id, uint64_t address, int flags);
int64_t SysvShmDetach(Process*, uint64_t address);
// Kernel-owned in/out storage: ds for IPC_SET/IPC_STAT/SHM_STAT(_ANY), info
// for IPC_INFO, usage for SHM_INFO.
int SysvShmControl(Process*, int id, int command, SysvShmDs* ds, SysvShmInfo* info, SysvShmUsage* usage);
// The IPC namespace is being destroyed: remove its identifiers. Memory still
// attached somewhere stays alive until its last mapping goes.
void SysvShmRetireNamespace(const IpcNamespace* scope);
}
