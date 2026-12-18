#pragma once
#include "mapping_transaction.h"

namespace brook {
// Device/file preparation happens outside AS.mutation and must stage every
// requested page before returning success. The caller retains range.backing
// and cancellation protection until this request returns.
struct UserMappingRequest {
    MappingRange range;
    uint64_t hint, length, preparedPages;
    bool fixed;
    int (*prepare)(MappingTransaction&,const UserMappingRequest&,void*);
    void* context;
    // Exact address with collision failure, including PROT_NONE reservations.
    // Checked and published under the same AS transaction/generation protocol.
    bool noReplace = false;
    // Only eager borrowed device mappings may select a nondefault cache type.
    // The caller must establish architectural PAT support and alias safety.
    uint64_t cacheFlags = 0;
    // x86-64 MAP_32BIT placement constraint, ignored for exact-address requests.
    // This constrains the gap search rather than moving the ordinary cursor.
    bool low32 = false;
    [[no_unique_address]] ActiveMappingGrowth::Source method{};
};
int64_t UserMappingCreate(Process* actor, AddressSpaceState* space, const UserMappingRequest& request);
int64_t UserMappingRemove(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length);
int64_t UserMappingProtect(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length, uint32_t protection);
// Retain each intersecting shared-file backing before dropping AS/file gates
// for range writeback and backend durability. Holes report ENOMEM after visiting
// other mapped regions; private/anonymous/device mappings need no writeback.
int64_t UserMappingSync(Process* actor,AddressSpaceState* space,uint64_t address,uint64_t length,uint64_t flags);
// Replace populated private anonymous pages with zeroed frames, preserving
// metadata/protections and fork peers. Old references retire after full TLB ACK.
int64_t UserMappingDiscardAnonymous(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length);
int64_t UserMappingAdviseFree(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length);
// MADV_DONTFORK(10)/DOFORK(11)/WIPEONFORK(18)/KEEPONFORK(19). The whole range
// must be mapped (ENOMEM otherwise, nothing changed); WIPEONFORK requires
// private anonymous memory and DOFORK refuses device mappings (EINVAL).
int64_t UserMappingAdviseDump(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length, bool exclude);
int64_t UserMappingAdviseFork(Process* actor, AddressSpaceState* space, uint64_t address,
                              uint64_t length, uint32_t advice);
// MADV_GUARD_INSTALL/REMOVE (Linux 6.13). Install discards the range's pages and
// makes it fault on any access; remove restores the permissions it had. Only
// private anonymous memory qualifies (EINVAL otherwise); holes give ENOMEM.
int64_t UserMappingAdviseGuard(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length, bool install);
// OK (0) when [address,address+length) is entirely mapped, else ENOMEM. For the
// populate/collapse advice, which must tell an unmapped hole from a denied access.
int64_t UserMappingRequireMapped(Process* actor, AddressSpaceState* space, uint64_t address, uint64_t length);
// Destination must be a fresh, unpublished user AS. Failure leaves its partial
// clone owned by destination teardown, which the caller must destroy. Parent
// CoW downgrades may remain after failure; they are acknowledged before return.
bool UserMappingClone(Process* actor, AddressSpaceState* source, AddressSpaceState* destination, uint16_t pid);
// Caller retains space and supplies a kernel buffer. Copies live argument bytes
// from readable user leaves while mutation prevents unmap/frame retirement.
// Read one resident user RAM page from a retained foreign address space.
bool UserMappingReadResidentPage(AddressSpaceState*,uint64_t address,uint64_t identity,void* out);
// environment: the exec environment strings instead of the arguments (/proc/<pid>/environ).
uint32_t UserMappingReadArguments(AddressSpaceState* space, uint64_t offset, void* buffer, uint32_t capacity, bool forCoreDump = false,
                                  bool environment = false);
// Procfs cmdline. Returns -EAGAIN when a mutation owns the address space.
int UserMappingTryReadArguments(AddressSpaceState* space, uint64_t offset, void* buffer, uint32_t capacity);
// Source allocation must remain owned while the snapshot translates and pins
// its pages. The returned descriptor owns those pins independently of the source.
MappingBacking* UserMappingBufferSnapshot(uint64_t kernelAddress,uint64_t length);
// Copies from pinned physical pages without depending on the source's kernel
// virtual address, which may have been retired. The caller retains descriptor
// and separately synchronizes concurrent writers; bounds are checked in full.
bool UserMappingBufferRead(MappingBacking* buffer,uint64_t offset,void* destination,uint64_t length);
// Kernel address of one 4 KiB page of the buffer (nullptr outside it), valid while the caller
// holds a reference: lets a reader copy out without a bounce buffer.
const void* UserMappingBufferPage(MappingBacking* buffer,uint64_t page);
bool UserMappingConfigureBuffer(UserMappingRequest& request,MappingBacking* buffer);
// Publishes a coherent process framebuffer source, retaining the new descriptor
// and releasing the old one outside the process framebuffer source lock. Caller owns the source pixels.
void UserFramebufferPublish(Process* process,MappingBacking* buffer,uint32_t* pixels,uint32_t bytes,
                             uint32_t width,uint32_t height,uint32_t stride);
int64_t UserMappingBufferAlias(Process* actor,AddressSpaceState* space,MappingBacking* buffer,uint32_t protection);
// Caller must hold a strong descriptor reference through return.
// Removes only ranges carrying this retained descriptor, including protection
// splits/remaps, while preserving newer MAP_FIXED replacements. Retires after ACK.
int64_t UserMappingRemoveBacking(Process* actor,AddressSpaceState* space,MappingBacking* backing);
// SysV shmdt: the range starting exactly at address must carry a backing whose
// final callback is release; every range of that one descriptor in this space
// is removed (protection splits included). -EINVAL when nothing matches.
int64_t UserMappingDetachAt(Process* actor,AddressSpaceState* space,uint64_t address,void (*release)(void*));
// Copies a kernel-owned argument buffer into prepared NX stack frames before
// any user leaf is published. Returns stack base and the optional argument VA.
int64_t UserMappingStack(Process* actor, AddressSpaceState* space, uint64_t size,
                          const void* arguments, uint64_t argumentLength, uint64_t* argumentAddress);
enum class UserPageAccess { Ready, Missing, Denied, OutOfMemory };
// Advisory preflight; the caller keeps space referenced. A leaf that already
// grants the access to user mode answers Ready without AS.mutation (see the
// safety argument at the definition); every other case takes the locked check.
UserPageAccess UserMappingPageAccess(Process* actor, AddressSpaceState* space, uint64_t address,
                                     uint32_t access, bool resolveCow);
int64_t UserMappingBreak(Process* actor, AddressSpaceState* space, uint64_t requested);
using UserRemapPreparation = int (*)(const MappingRange& range,uint64_t newLength,void* context);
int64_t UserMappingResize(Process* actor, AddressSpaceState* space, uint64_t source,uint64_t oldLength,
                          uint64_t newLength,uint64_t flags,uint64_t destination,
                          UserRemapPreparation prepare,void* context);
}
