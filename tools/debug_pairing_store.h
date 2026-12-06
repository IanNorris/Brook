#pragma once

#include "update/debug_pairing_lifecycle.h"
#include "update/debug_pairing_state.h"
#include <sys/types.h>

namespace brook::debug_pairing {

// checkedRoot must be the root of the mounted, checked, writable data volume.
// Production calls use uid/gid zero. The alternate owner is for host fixtures.
int OpenPairingStore(int checkedRoot, bool create, uid_t owner = 0, gid_t group = 0);
PolicyRead ReadPairingStore(int directory, StoreState& record, uid_t owner = 0, gid_t group = 0);
int WritePairingStore(int directory, const StoreState& record, uid_t owner = 0, gid_t group = 0);

// The RTX recovery envelope has distinct fixed names. Dell's established
// state reader and writer continue to use their original layout and files.
inline constexpr size_t RtxRecoveryBytes=236;
using RtxRecoveryImage=uint8_t[RtxRecoveryBytes];
PolicyRead ReadRtxRecoveryImage(int directory,RtxRecoveryImage& image,uid_t owner=0,gid_t group=0);
int WriteRtxRecoveryImage(int directory,const RtxRecoveryImage& image,uid_t owner=0,gid_t group=0);

} // namespace brook::debug_pairing
