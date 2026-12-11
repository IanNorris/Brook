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
void CryptVolWipeKeys();
#endif

} // namespace brook
