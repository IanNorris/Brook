#pragma once
// BRKVOL1 encrypted data volumes (design phases 2 and 5), kernel side.
// Compiled only with -DBROOK_VOLUME_ENCRYPTION=ON (off for every hardware set),
// and inert at run time unless the boot flags arm it:
//   volume-encryption  claim BRKVOL1 partitions, `cryptvol` console commands,
//                      the XTS block adapter and the ext2 mount at /data/crypt
//   tpm-seal           PCR 12 authority measurement, TPM-only / TPM+PIN slot
//                      unlock and enrolment, post-unlock PCR 12 cap
// Both default off.
#include <stdint.h>

namespace brook {
struct Device;

#if defined(BROOK_VOLUME_ENCRYPTION)
// Called for each GPT partition before the generic filesystem probe. True when
// the partition is a BRKVOL1 volume this boot will handle (skip the probe).
bool CryptVolClaimPartition(Device* partition);
// After storage probing: PCR 12 measurement, automatic TPM-only unlock of the
// claimed volumes, then the post-unlock cap (design 5.4).
void CryptVolBoot();
// Console: `cryptvol status`, `cryptvol enroll [tpm-only|tpm-pin FILE]` (bare
// enroll = TPM-only, the dev default), `cryptvol unlock passphrase|recovery FILE`
// (QEMU test kernels; the prompt is not written yet), `cryptvol cap`.
int CryptVolCommand(int argc, const char* const* argv);
// Shutdown/restart: forget every volume key (called before the final TPM Shutdown).
void CryptVolWipeKeys();
#endif

} // namespace brook
