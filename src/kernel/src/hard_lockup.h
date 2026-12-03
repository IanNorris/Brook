#pragma once

#include <stdint.h>
#include "hard_lockup_model.h"

extern "C" uint8_t g_hardLockupNmiRequested;

namespace brook {

// Called before the scheduler runs, then from the local periodic timer only.
void HardLockupConfigure(bool requested);
void HardLockupTick();
struct HardLockupSnapshot {
    uint64_t sequence, rip, rsp, rbp, flags, tsc, ticks;
    uint64_t trace[hardlockup::MaxFrames];
    uint32_t frames;
};
bool HardLockupRead(uint32_t cpu, HardLockupSnapshot& snapshot);
void HardLockupHarvest();
bool HardLockupProbeFault(uint64_t rip, uint64_t& fixup);
#if defined(BROOK_REGISTER_TEST_HOOKS)
void HardLockupQemuSelfTestStart();
#endif

} // namespace brook
