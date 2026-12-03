#pragma once
// M5.1: /dev/dri/renderD130, the nouveau uAPI subset for Mesa NVK (nv_drm_core.h). Enabled
// only after GSP-RM publishes the device (NvDrmPublish) and with /etc/nv-drm present; on
// every other image it stays off and all of these refuse.
#include <stdint.h>
#include "nv_drm_core.h"
#include "nv_drm_page_census.h"

namespace brook {
struct MappingBacking;
// GART BO pages (live backend sys_alloc cookie): contiguous, freed when `life` drops to zero
// (the BO and every CPU mapping of it hold a reference).
struct NvDrmSysPages { uint64_t phys, bytes; MappingBacking* life; bool glass; };
void NvDrmExecDumpVerb(const char* args);
void NvDrmPublish(const nvdrm::DeviceInfo& info, const nvdrm::Backend* backend);   // nv_gsp_live, once RM is up
void NvDrmCompletionIrqNotify();
uint64_t NvDrmCompletionIrqWatchdogs();
void NvDrmCompletionIrqSetActive(bool active);
void NvDrmRetract();                                 // before RM unload
// A thread group began exiting (scheduler group-exit / fatal-signal paths; ISR-safe, lock-free).
// Render files it last submitted on are abandoned by the poller (nvdrm::Abandon): fatal cancels
// their queued jobs at once; any exit signals what is left with an error after 1 s.
void NvDrmGroupExiting(uint16_t tgid, uint64_t group, bool fatal);
nvdrm::ExecHealth NvDrmExecHealth();   // `nv-gsp vm heap` exec_health
// Kernel diagnostic only. Original allocation-owner rows include detached
// PRIME/quarantine charges after the owning render file has closed.
// Returns total matching rows. Writes min(cap, total-offset) rows, newest
// owner first. pid=0 selects all. Counts persist while BO references survive.
uint32_t NvDrmMemoryOwners(nvdrm::MemoryOwnerSnapshot* out, uint32_t cap,
                          uint32_t offset = 0, uint32_t pid = 0);
uint64_t NvDrmMemoryAllocationFailures(); // cumulative, including pruned/exited owners
uint64_t NvDrmFileOpenRefusals();        // opens refused because the file table was full
bool NvDrmNodeEnabled();
const char* NvDrmSysAttrContent(const char* path);   // /sys/dev/char/226:130/device/*
bool NvDrmSysIsDir(const char* path);
struct NvDrmFile;
NvDrmFile* NvDrmFileCreate();
void NvDrmFileRef(NvDrmFile* f);
void NvDrmFileUnref(NvDrmFile* f);
int64_t NvDrmIoctl(NvDrmFile* f, uint64_t cmd, uint64_t arg);
// Translate a pinned BO range for a user VMA. On success life owns a reference.
bool NvDrmMapBacking(uint32_t domain, uint64_t backing, uint64_t size, uint64_t offset,
                     uint64_t length, uint64_t* phys, MappingBacking** life, bool* wc);
bool NvDrmMapBo(NvDrmFile* f, uint64_t offset, uint64_t length, uint64_t* phys, MappingBacking** life, bool* wc);
// `nv-gsp vm census` (nv_drm_page_census.h): one row per open file, each counted under its own
// lock and released before the next. pid != 0 keeps that process's files (and files too busy to
// read, pid unknown) and accumulates their VRAM mappings into detail.
struct NvDrmCensusFile { uint32_t pid; bool open, busy; uint64_t hold_us; nvdrm::CensusTotals t; };
uint32_t NvDrmPageCensus(NvDrmCensusFile* out, uint32_t cap, uint32_t pid, nvdrm::CensusDetail* detail);
// The file's core under its lock (nullptr if the file has no backend); always unlock.
nvdrm::File* NvDrmFileLock(NvDrmFile* f);
void NvDrmFileUnlock(NvDrmFile* f);

// PRIME (nv_drm_prime.cpp, nv_drm_prime.h). renderD130 PRIME_HANDLE_TO_FD/FD_TO_HANDLE and
// SYNCOBJ_HANDLE_TO_FD/FD_TO_HANDLE; FdType::NvPrime descriptors hold one Shared reference.
int64_t NvDrmPrimeIoctl(NvDrmFile* f, uint64_t cmd, uint64_t arg);
void NvPrimeRef(void* shared);
void NvPrimeUnref(void* shared);
uint64_t NvPrimeBytes(void* shared);
uint64_t NvPrimeIdentity(void* shared);
int64_t NvPrimeFdIoctl(void* shared, uint64_t cmd, uint64_t arg);   // DMA_BUF_IOCTL_*
// Check an opaque, pitch-linear VRAM PRIME source up to length bytes. The
// caller must hold a reference and keep its producer idle through the copy.
bool NvPrimeLinearVram(void* shared, uint64_t length, uint64_t* phys);
bool NvPrimeTuringBlockVram(void* shared,uint64_t length,uint32_t blockHeightLog2,uint64_t* phys);
bool NvPrimeMapBo(void* shared, uint64_t offset, uint64_t length, uint64_t* phys, MappingBacking** life, bool* wc);
}
