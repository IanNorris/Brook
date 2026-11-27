#pragma once
#include <stdint.h>
namespace brook
{
struct VfsFsOps;
struct UserNamespace;
// The prepared instance remains caller-owned until MountFresh succeeds.
struct Tmpfs;
inline constexpr uint64_t TmpfsDefaultBytes = 16ULL * 1024 * 1024;
// Boot-only, lazy-allocation aggregate limit. The larger profile is an opt-in
// comparison, not a promise that this memory is reserved or reclaimable.
inline uint64_t TmpfsBootBudget(uint64_t freePages, bool largerProfile)
{
    uint64_t pages = freePages / (largerProfile ? 4 : 8);
    constexpr uint64_t maxPages = 0x7ffffffffffff000ULL / 4096;
    if (pages > maxPages) pages = maxPages;
    return pages * 4096;
}
// Diagnostic opt-in can devote more of the existing aggregate budget to the
// desktop mount. This changes no reservation and never enlarges the aggregate.
inline uint64_t TmpfsDesktopBudget(uint64_t aggregateBytes, bool widerDesktop)
{
    const uint64_t pages = aggregateBytes / 4096;
    const uint64_t desktopPages = widerDesktop ? pages - pages / 4 : pages / 2;
    return desktopPages * 4096;
}
// Boot-time aggregate charged-memory budget. Configuration is rejected while
// any instance exists; allocation remains lazy and each mount has its own quota.
int TmpfsConfigureByteBudget(uint64_t bytes);
uint64_t TmpfsMaximumBytes();
const VfsFsOps *TmpfsOperations();
Tmpfs *TmpfsCreate(uint32_t uid, uint32_t gid, UserNamespace *owner, uint64_t flags, int *error,
                   uint16_t rootMode=01777, uint64_t byteLimit=TmpfsDefaultBytes);
int TmpfsDestroy(Tmpfs *);
// Boot-only device directory (devtmpfs equivalent): root-owned 0755, reports
// nosuid, and is the only kind of instance that accepts character devices.
Tmpfs *TmpfsCreateDeviceDirectory(int *error, uint64_t byteLimit = 64 * 1024);
// Private device tree metadata. PTY endpoint allocation is a separate driver.
Tmpfs *TmpfsCreatePtyDirectory(uint32_t uid,uint32_t gid,UserNamespace* owner,
                              uint16_t ptmxMode,int* error);
// Kernel publication of one device-directory root entry: a
// directory, a character device (mode S_IFCHR|perm, Linux-encoded rdev) or a
// symlink (target). Userspace mknod remains FIFO-only.
int TmpfsSeedEntry(Tmpfs *, const char *name, uint16_t mode, uint64_t rdev = 0, const char *target = nullptr,
                   uint32_t uid = 0, uint32_t gid = 0);
// Kernel-only metadata publication on a pinned, read-only instance.
Tmpfs* TmpfsCreateMetadataFs(int* error, bool sysfs);
int TmpfsSeedMetadata(Tmpfs*, const char* path, uint16_t mode, const char* target,
                      const void* bytes, uint32_t length);
void TmpfsRemoveMetadata(Tmpfs*, const char* path);
void TmpfsRemoveCharDevice(Tmpfs *, const char *name, uint64_t rdev);
struct TmpfsUsage
{
    uint64_t bytes, inodes, mounts;
};
TmpfsUsage TmpfsGlobalUsage();
} // namespace brook
