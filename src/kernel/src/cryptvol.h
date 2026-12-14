#pragma once
#include <stdint.h>
// BRKVOL1 encrypted data volumes (design phases 2 and 5), kernel side.
// Hardware keys come only from the verified loader's versioned handoff.
// Disposable QEMU kernels retain the standalone TPM test fixture.
namespace brook {
struct Device;
struct BootVolumeKeyIdentity;

#if defined(BROOK_VOLUME_ENCRYPTION)
// A claimed encrypted partition skips the generic filesystem probe.
bool CryptVolClaimPartition(Device* partition);
// Consume one matching firmware key, or discard it at the end of storage probing.
void CryptVolFinishBoot();
// Private read-only view of a partition on the checked USB-system parent.
void CryptVolMountUsbBacking(Device* view, const BootVolumeKeyIdentity& scope, uint8_t* nextDrive);
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
void CryptVolBootDisposableTest();
#endif
int CryptVolCommand(int argc, const char* const* argv);

// Format an admitted, writable BRKVOL target view (12 Dec, owner receipt
// path). Writes the data area's ext2 metadata through the cipher, then both
// header copies last, reads them back, and mounts the volume read-write at
// /mnt/crypt. The only key slot is a recovery-key slot; the loader enrolls
// the TPM-only slot on the first boot that is unlocked with that key.
// recovery receives the 56-character key text (NUL-terminated); the caller
// shows it once and wipes it. uuid may be null (random) or 16 bytes chosen
// in advance so a loader descriptor can be built before formatting.
struct CryptVolFormatResult {
    int error = 0;
    const char* stage = "";
    uint8_t uuid[16]{};
    uint64_t dataOffset = 0, dataBytes = 0, ext2Blocks = 0;
    uint32_t ext2Groups = 0;
    bool mounted = false;
    char recovery[88]{};  // BRKVOL_RECOVERY_TEXT (86): v2, 14 groups of 5 + trailing check, NUL
};
CryptVolFormatResult CryptVolFormat(Device* view, const uint8_t* uuid, bool overwrite);
bool CryptVolEnabled();
void CryptVolWipeKeys();
// Shutdown, after the VFS sync: mark tracked writable volumes' ext2 clean
// (13 Dec). Never fails the shutdown; a volume left unclean is reported at
// the next mount.
int CryptVolFinalSync(int syncError);
// After SchedulerInit: start the XTS helper threads (volumes unlock earlier,
// so until then every transform runs on the calling thread).
void CryptVolStartWorkers();
// Drop the /media views Files lists (cryptvol_desktop.h) so a following
// unmount of /mnt/crypt releases the filesystem. False if one stayed busy.
bool CryptVolWithdrawDesktopViews();
// /proc/brook_cryptvol: per-volume adapter counters (io-perf, 12 Dec).
uint32_t CryptVolStatsText(char* out, uint32_t capacity);
#if defined(BROOK_TPM_SEAL)
// Reseal option C (13 Dec): seal a TPM-only slot for a staged loader to the
// PCR 4 it will measure (predicted from this boot's event log and the two
// images). Called by the boot-stick promotion after its signature check;
// returns 0 when sealed, already sealed or not needed. Never blocks the
// promotion: on failure the next boot asks for the recovery key once.
int CryptVolPresealLoader(const uint8_t* current, uint32_t currentBytes, const uint8_t* staged, uint32_t stagedBytes);
const char* CryptVolPresealStatus();
#endif
#endif

} // namespace brook
