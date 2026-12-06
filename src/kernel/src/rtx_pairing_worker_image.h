#pragma once

#include "exec_image.h"

namespace brook {

constexpr char RtxPairingWorkerPath[] = "/boot/BRKPAIR.ELF";
constexpr uint64_t RtxPairingWorkerLimit = 2 * 1024 * 1024;

// Returns an exact, static in-image worker. The caller owns the executable
// only upon success; an unsafe boot or substituted image leaves it empty.
int RtxPairingReadWorker(ExecutableImage& image);

} // namespace brook
