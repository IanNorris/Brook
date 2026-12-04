#pragma once

#include "nv_glass_vblank_phase.h"

namespace brook {

bool DesktopVblankPinBootConsumer(uint64_t incarnation);
void DesktopVblankRevokeBootConsumer(uint64_t incarnation);
bool DesktopVblankClockCommand(const char* command);

struct NvGlassVblankControl {
    uint64_t consumer = 0;
    uint64_t epoch = 0;
    uint64_t nextProvider = 0;
    uint64_t provider = 0;
    bool enabled = false;
    bool overridden = false;
    bool issued = false;
    bool acknowledged = false;
    BrookGpuNvVblankClock offer{};
    BrookGpuNvVblankClock accepted{};

    bool Requested(bool boot) const { return overridden ? enabled : boot; }
    void Set(bool on, bool boot) {
        if (Requested(boot) != on) {
            ++epoch;
            issued = acknowledged = false;
        }
        overridden = true;
        enabled = on;
    }
    bool Pin(uint64_t owner) {
        if (!owner || consumer) return false;
        consumer = owner;
        return true;
    }
    void Revoke(uint64_t owner) {
        if (consumer && consumer == owner) {
            consumer = 0;
            issued = acknowledged = false;
        }
    }
    void Provider(bool attached) {
        provider = attached ? ++nextProvider : 0;
        issued = acknowledged = false;
    }
    bool Current(const BrookGpuNvVblankClock& wire, uint64_t owner, uint64_t display) const {
        return consumer && consumer == owner && epoch == wire.epoch &&
               provider == wire.provider && display == wire.display;
    }
    void Offer(const BrookGpuNvVblankClock& wire, bool copied) {
        if (copied && wire.state == BROOK_GPU_NV_VBLANK_CLOCK_BUSY) return;
        offer = wire;
        issued = copied && (wire.state == BROOK_GPU_NV_VBLANK_CLOCK_OFF ||
                            wire.state == BROOK_GPU_NV_VBLANK_CLOCK_READY);
        if (!issued) acknowledged = false;
    }
    bool Acknowledge(const BrookGpuNvVblankClock& wire, uint64_t owner, uint64_t display,
                     bool boot, uint64_t nowUs) {
        if (!Current(wire, owner, display) || !issued ||
            offer.epoch != wire.epoch || offer.provider != wire.provider || offer.display != wire.display ||
            offer.state != wire.state || wire.reserved || wire.phase.reserved ||
            offer.phase.observedUs != wire.phase.observedUs || offer.phase.phaseUs != wire.phase.phaseUs ||
            offer.phase.periodUs != wire.phase.periodUs ||
            wire.state != (Requested(boot) ? BROOK_GPU_NV_VBLANK_CLOCK_READY : BROOK_GPU_NV_VBLANK_CLOCK_OFF))
            return false;
        if (wire.state == BROOK_GPU_NV_VBLANK_CLOCK_READY && !Fresh(nowUs)) return false;
        accepted = wire;
        acknowledged = true;
        return true;
    }
    bool Fresh(uint64_t nowUs) const {
        const uint64_t observedUs = offer.phase.observedUs;
        return observedUs && observedUs <= nowUs && nowUs - observedUs <= BROOK_NV_VBLANK_MAX_AGE_US;
    }
};

}
