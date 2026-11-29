#pragma once
#include <stdint.h>

namespace brook::nvdisp {

// ABI from NVIDIA 570.144 ctrl0073 and cl2080_notification.h.
constexpr uint32_t kRmDisplayCommonClass = 0x0073;
constexpr uint32_t kRmGetActive = 0x73010c;
constexpr uint32_t kRmGetOutput = 0x73028b;
constexpr uint32_t kRmDpCtrl = 0x731343;
constexpr uint32_t kRmHotplugNotify = 1, kRmDpIrqNotify = 7;

struct DpRmActive { uint32_t subdevice, head, flags, displayId; };
struct DpRmOutput {
    uint32_t subdevice, displayId, index, type, protocol;
    uint32_t ditherType, ditherAlgo, location, rootPortId, dcbIndex;
    uint64_t vbiosAddress;
    uint8_t litByVbios, dynamic;
};
struct DpRmCtrl {
    uint32_t subdevice, displayId, command, data, error, retryMs, eightLaneDpcd;
};
static_assert(sizeof(DpRmOutput) == 56 && sizeof(DpRmCtrl) == 28);

inline bool DpRmRouteMatches(const DpRmActive& active, const DpRmOutput& out,
                             unsigned sor, unsigned link)
{
    const uint32_t id = active.displayId;
    return id && !(id & (id - 1)) && out.displayId == id &&
           out.type == 2 && out.index == sor && (link == 1 || link == 2) &&
           out.protocol == (link == 1 ? 8u : 9u) && !out.dynamic;
}

inline bool DpLinkConfigValid(unsigned rate, unsigned lanes)
{
    return (lanes == 1 || lanes == 2 || lanes == 4) &&
           (rate == 0x06 || rate == 0x0a || rate == 0x14 || rate == 0x1e);
}

inline DpRmCtrl DpRmTrainSink(uint32_t displayId, unsigned rate, unsigned lanes,
                              uint8_t cap2, uint8_t cap3)
{
    uint32_t command = (1u << 13) | 3u; // Train target, set bandwidth and lane count.
    if (cap2 & 0x80u) command |= 1u << 7; // Enhanced framing.
    if ((cap2 & 0x20u) && !(cap3 & 0x80u)) command |= 1u << 10;
    return {0, displayId, command, rate << 8 | lanes, 0, 0, 0};
}

inline uint32_t DpRmRead32(const uint8_t* data)
{
    return uint32_t(data[0]) | uint32_t(data[1]) << 8 |
           uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
}

// rpc_post_event_v17_00 has 32 bytes of fixed storage; the flexible
// notification starts at byte 29 before the ABI's trailing alignment.
inline uint32_t DpRmEventMask(const uint8_t* data, uint32_t bytes, uint32_t client,
                              uint32_t hpd, uint32_t irq)
{
    if (bytes < 32 || DpRmRead32(data) != client || DpRmRead32(data + 20)) return 0;
    const uint32_t handle = DpRmRead32(data + 4);
    const uint32_t size = DpRmRead32(data + 24);
    if (size != bytes - 32) return 0;
    if (hpd && handle == hpd && size == 8)
        return DpRmRead32(data + 29) | DpRmRead32(data + 33);
    if (irq && handle == irq && size == 4) return DpRmRead32(data + 29);
    return 0;
}

} // namespace brook::nvdisp
