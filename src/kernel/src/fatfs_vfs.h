#pragma once
#include <stdint.h>
#include "../../shared/update/boot_catalog.h"

// FatFS VFS driver — registers "fatfs" filesystem with the VFS layer.
// Call FatFsVfsRegister() at boot before any VfsMount("...", "fatfs", ...).

namespace brook {

struct Vnode;
// Boot-only: presents the pinned RAM initrd entry as an IANA zoneinfo symlink.
int FatFsInstallBootLocaltime(const char* target);
struct FatImageLease;
struct FatPrivateMount;
struct Device;
#if defined(BROOK_GENERIC_INSTALL)
using GenericEspFatOperation = int (*)(const char* privateDrive, void* context);
// Synchronous kernel-only operation on the verified generic boot ESP. The
// callback closes its handles before returning and must not call the VFS.
int FatFsGenericEspTransaction(uint8_t pdrv, Device* esp, uint64_t inventoryEpoch,
                               GenericEspFatOperation, void* context);
int FatFsGenericEspReadTransaction(uint8_t pdrv, Device* esp, uint64_t inventoryEpoch,
                                   GenericEspFatOperation, void* context);
#endif
namespace features { struct Journal; struct TrialState; struct Config; enum class Origin; }
// Fixed feature-journal commit on an unpublished boot ESP binding. Caller
// owns the disk write reservation and the boot-stick transaction lock.
int FatFsCommitFeatureKeep(uint8_t pdrv, Device* device, const features::Journal& expected,
                           const features::TrialState& kept, features::Origin origin);
// Back up the current EFI/BOOT/BOOTX64.EFI as B<its SHA>.EFI (or accept an
// identical copy), then make the staged B<candidate>.EFI the default.
// previous receives the old default's SHA-256 whenever it could be read.
int FatFsPromoteRtxLoader(uint8_t pdrv, Device* device, const uint8_t candidate[32], uint8_t previous[32]);
// Read EFI/BOOT/BOOTX64.EFI and the staged B<candidate>.EFI (each 512 B to
// capacity bytes) for the TPM pre-seal; the staged copy must hash to candidate.
int FatFsReadRtxLoaders(uint8_t pdrv, Device* device, const uint8_t candidate[32], uint8_t* current,
                        uint32_t& currentBytes, uint8_t* staged, uint32_t& stagedBytes, uint32_t capacity);
int FatFsAcceptLegacyBootTrial(uint8_t pdrv, Device* device, uint64_t revision);
int FatFsSetBootStickTrialKeep(uint8_t pdrv, Device* device, bool rearm);
struct BootModuleFailureRecord;
int FatFsRecordBootModuleFailure(uint8_t pdrv, Device* device, const BootModuleFailureRecord& record);
struct TpmShutdownLog;
int FatFsRecordTpmShutdown(uint8_t pdrv, Device* device, const TpmShutdownLog& record);
int FatFsApproveBootCatalogEntry(uint8_t pdrv, Device* device, const BrookBootCatalogEntry& entry,
                               uint64_t date, uint32_t platform);
int FatFsSetBootCatalogTrialKeep(uint8_t pdrv, Device* device, uint64_t id, uint64_t token, bool rearm);
struct BootCatalogDesktopRequest;
struct BootCatalogDesktopPlan;
int FatFsPublishBootCatalogDesktop(uint8_t pdrv, Device* device, unsigned slot, const uint8_t* table,
                                   uint64_t length, const BootCatalogDesktopRequest& request,
                                   const BootCatalogDesktopPlan& plan);
#if defined(BROOK_SSD_GUARDED_DESKTOP)
int FatFsChangeGuardedBootCatalog(FatPrivateMount* session, unsigned slot, const uint8_t* table,
                                 uint64_t length, const BootCatalogDesktopRequest& request,
                                 const BootCatalogDesktopPlan& plan, const BrookBootCatalogEntry& approved);
#endif
// The caller verifies the record and authority for its origin before staging.
namespace features { struct PreparedFeatureKeep; enum class GuardedKeep; }
int FatFsPrepareGlassKeep(uint8_t drive,Device* device,const features::Config& proposal,
                         const features::Journal& expected,features::PreparedFeatureKeep& staged);
features::GuardedKeep FatFsPublishGlassKeep(uint8_t drive,Device* device,
                                           const features::PreparedFeatureKeep& staged,
                                           bool (*authorize)(void*),void* context);
features::GuardedKeep FatFsReconcileGlassKeep(uint8_t drive,Device* device,
                                             const features::PreparedFeatureKeep& staged);
int FatFsStageVerifiedFeature(uint8_t pdrv, Device* device, const features::Config& proposal,
                            features::Journal* published = nullptr, const uint64_t* expectedRevision = nullptr,
                            bool runtime = false);
#if defined(BROOK_SSD_GUARD_CHECK)
struct GuardFatProfile;
// Diagnostic only: reserves an exclusive read-only FAT slot for this boot,
// verifies mounted geometry and reads both fixed records without publishing
// a mount or granting recovery/write authority. Outputs are cleared on error.
int FatFsGuardInspectReadOnly(uint8_t pdrv, Device* device, const GuardFatProfile& profile,
                              uint8_t (&records)[2][128]);
#if defined(BROOK_SSD_GUARD_TRANSACTION)
bool FatFsPrivateRecoveryGeometryMatches(FatPrivateMount* mount,const GuardFatProfile& profile);
// 0 rejected, 1 uncertain, 2 pending records durably verified. One shot;
// never grants data-partition or normal boot authority.
int FatFsPrivateRecoveryTestPending(FatPrivateMount* mount,const char* identity,uint32_t failAt);
#if defined(BROOK_SSD_AUTO_RECOVERY)
int FatFsPrivateRecoveryBeginAttempt(FatPrivateMount* mount,const char* identity,uint8_t* expected);
#endif
#if defined(BROOK_SSD_GUARD_COMPLETION)
int FatFsPrivateRecoveryTestComplete(FatPrivateMount* mount,const char* identity,const uint8_t* pending,uint32_t failAt);
#endif
#endif
#endif
void FatFsVfsRegister();
// Pin the existing initrd hardware-update key by FAT object identity. No
// key bytes are read. The key is optional on non-maintenance images.
int FatFsProtectBootKey();
// Flush dirty ordinary FAT mounts, retaining failures for the next pass.
int FatFsBackgroundSync();
// Boot-only, one-shot mount on a pinned exclusive binding. It is not inserted
// in a VFS namespace and, once bound, remains reserved until reboot even if
// mounting fails.
// This does not by itself authorize recovery writes.
bool FatFsMountPrivateRecovery(uint8_t pdrv, Device* expected, FatPrivateMount** out);
// One-shot, read-only inspection of the two fixed guard files. Successful or
// failed partial preparation remains pinned for the boot; output buffers may
// be partially filled on failure. No write authority or namespace entry is
// exposed. Success does not validate record contents or third-file crosslinks.
int FatFsPrivateRecoveryInspect(FatPrivateMount* mount, void* first128, void* second128);
#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_AUTO_RECOVERY)
// Retain a checked fixed journal on the private recovery mount for this boot.
int FatFsPrivateRecoveryPinJournal(FatPrivateMount* mount);
#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_GUARDED_DESKTOP)
int FatFsPrivateRecoveryPublishJournalTest(FatPrivateMount* mount,bool missingTarget=false,uint64_t* publication=nullptr);
#endif
#if defined(BROOK_SSD_GUARD_PENDING_TEST)
int FatFsPrivateRecoveryArmJournalTest(FatPrivateMount* mount);
#endif
#if defined(BROOK_SSD_AUTO_RECOVERY)
int FatFsPrivateRecoveryArmJournal(FatPrivateMount* mount);
int FatFsPrivateRecoveryReadPanic(FatPrivateMount* mount,uint8_t* out,uint32_t capacity,
                                  uint64_t* sequence,uint32_t* bytes,uint32_t* crc,unsigned rank=0);
struct GuardRecoverySlotState;
// 0 pinned and validated, 1 genuinely absent on a legacy ESP, negative on
// malformed contents or discovery failure.
int FatFsPrivateRecoveryPinSlotHealth(FatPrivateMount* mount, const char (&identity)[97], bool third=false);
int FatFsPrivateRecoverySlotStatus(FatPrivateMount* mount, GuardRecoverySlotState& out);
// Restore one attempt for the previous slot following checked repair and
// profile admission. Refuse if the retained journal or selectors changed.
int FatFsPrivateRecoveryRetryRepairedProfile(FatPrivateMount* mount,const GuardRecoverySlotState& observed);
#if defined(BROOK_SSD_GUARDED_DESKTOP)
struct AcShutdownRecord;
struct BootGuardSlot;
// One when the canonical slot journal still matches a validated live pin,
// zero when there is no pin, and a negative error on uncertain state.
int FatFsPrivateRecoveryCheckPinnedSlotHealth(FatPrivateMount*,const uint8_t (&digest)[32]);
int FatFsPrivateRecoveryStartSlot(FatPrivateMount* mount, const BootGuardSlot& slot,
                                  uint32_t& starts, bool& newGeneration);
int FatFsPrivateRecoveryRejectSlotModule(FatPrivateMount* mount, const BootGuardSlot& slot);
enum class GuardSlotCompletion { Confirmed, ProfileRejected, CheckedShutdown };
int FatFsPrivateRecoveryFinishSlot(FatPrivateMount* mount, GuardSlotCompletion completion);
int FatFsPrivateRecoveryBootModuleFailure(FatPrivateMount*, BootModuleFailureRecord&, bool write);
// Call only on the checked, private ESP before publishing the desktop mount.
int FatFsPrivateRecoveryPinAcShutdown(FatPrivateMount* mount,AcShutdownRecord& previous);
// Shutdown coordinator only, after checked filesystem sync and clean readback.
bool FatFsPrivateRecoveryWriteAcShutdown(FatPrivateMount* mount,const char (&bootId)[33]);
#endif
#endif
#endif
// True only for a streaming regular FIL whose retained drive binding is immutable.
bool FatFsFileSourceReadOnly(Vnode* node);

// Boot-only fixed-image ownership. The caller must privately own the sole
// reference to an uncached read/write FAT vnode. Acquisition retains it and
// rejects all other open handles. The source cannot be reopened, mapped,
// resized or renamed while leased. No path resolution occurs during I/O.
int FatFsAcquireImageLease(Vnode* node, uint64_t bytes, FatImageLease** out);
// Same exclusive retained ownership for one pre-existing 128-byte recovery
// guard. The image API's sector alignment requirements remain unchanged.
int FatFsAcquireGuardLease(Vnode* node, FatImageLease** out);
// Atomically sync the retained guard and read its 128 bytes through diskio,
// bypassing FatFs file/windows. Errors poison the lease and retain ownership.
int FatFsGuardFlushReadback(FatImageLease* lease, void* out);
// Both live leases must be retained without concurrent release. Checks that
// their identities and one-cluster allocations differ on the same FAT mount;
// does not establish exclusive ownership of the rest of the mount.
int FatFsGuardPairValidate(FatImageLease* first, FatImageLease* second);
// Copy the fixed journal file's sector map relative to its bound device. The
// lease stays pinned. This does not rule out third-file crosslinks or grant
// raw-write authority.
int FatFsJournalSectorMap(FatImageLease* lease, uint64_t* out, uint32_t sectors);
int FatFsImageRead(FatImageLease* lease, uint64_t offset, void* out, uint32_t bytes);
int FatFsImageWrite(FatImageLease* lease, uint64_t offset, const void* in, uint32_t bytes);
int FatFsImageFlush(FatImageLease* lease);
// Borrowed backing binding while the lease is retained.
Device* FatFsImageLeaseDevice(FatImageLease* lease);
// No concurrent callers or published filesystem/device may remain. On error
// the lease stays valid and pinned; never discard dirty state after failed sync.
// Release performs VFS finalization outside the FAT mutex.
int FatFsReleaseImageLease(FatImageLease* lease);

} // namespace brook
