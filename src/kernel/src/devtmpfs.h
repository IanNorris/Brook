#pragma once
#include <stdint.h>

namespace brook {

// Linux new_encode_dev() for the character device numbers seeded below.
constexpr uint64_t DevEncode(uint32_t major, uint32_t minor)
{
    return (minor & 0xffu) | (uint64_t{major & 0xfffu} << 8) | (uint64_t{minor & ~0xffu} << 12);
}

// Existing OSS DSP identity, shared by the boot metadata and descriptor fstat.
inline constexpr uint64_t DspDeviceNumber = DevEncode(14, 3);

struct Tmpfs;
// Prepare the boot device directory with the kernel-owned seed entries.
// The caller owns the returned instance until it is mounted.
Tmpfs* DevtmpfsCreateBootDirectory(int* error);

// Mount the boot /dev: a root-owned 0755, nosuid tmpfs (reported as "tmpfs")
// holding the standard character devices (null, zero, full, random, urandom,
// tty, console, dsp metadata), /dev/fd and stdio links, and the dri/shm
// directories that later boot steps use. The standard device inodes carry
// st_rdev, so whole-directory and single-node binds keep those devices working.
// DSP activation uses the existing canonical path broker.
// Must run after the tmpfs budget is configured and before the canonical
// device anchors are initialised. Non-fatal: returns a negative errno.
int DevtmpfsMountBoot();

} // namespace brook
