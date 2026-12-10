#pragma once
#include <stdint.h>
#include <stddef.h>

namespace brook::nvdisp {

// ABI from NVIDIA 570.144 ctrl0073 and cl2080_notification.h.
constexpr uint32_t kRmDisplayCommonClass = 0x0073;
constexpr uint32_t kRmGetActive = 0x73010c;
constexpr uint32_t kRmGetOutput = 0x73028b;
constexpr uint32_t kRmDpCtrl = 0x731343;
constexpr uint32_t kRmDpConfigStream = 0x731362;
constexpr uint32_t kRmHotplugNotify = 1, kRmDpIrqNotify = 7;
constexpr bool DpRmMayChangeStream(uint32_t command)
{
    return command == kRmDpCtrl || command == kRmDpConfigStream;
}

struct DpRmResult {
    uint32_t command = 0, status = 0, displayId = 0, trainError = 0, retryMs = 0;
    uint32_t trainCommand = 0, trainData = 0;
    bool controlOk = false;
};
struct DpRmTraceSample {
    const char* phase;
    uint32_t ids[2]{};
    uint64_t ageUs[2]{};
    uint32_t activeOk = 0;
    uint32_t wantedCommand = 0, wantedData = 0;
    uint32_t command = 0, data = 0, error = 0, retryMs = 0, status = 0;
    bool training = false, controlOk = false;
};
struct DpRmTraceObserver {
    void (*sample)(void*, const DpRmTraceSample&);
    void* context;
    unsigned generation;
};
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

// NV0073_CTRL_CMD_DP_CONFIG_STREAM_PARAMS, 570.144 ctrl0073dp.h.
// The fixed-SST path leaves the intervening MST fields zero.
struct DpRmStream {
    uint32_t subdevice, head, sor, link;
    uint8_t enableOverride, mst, pad0[2];
    uint32_t multistreamMode, hBlankSymbols, vBlankSymbols, colorFormat;
    uint8_t twoHeads, pad1[3];
    uint32_t mstFields[7];
    uint8_t enhancedFraming, pad2[3];
    uint32_t tuSize, watermark;
    uint8_t audioOverRightPanel, pad3[3];
};
static_assert(sizeof(DpRmStream) == 84 && offsetof(DpRmStream, enhancedFraming) == 68 &&
              offsetof(DpRmStream, tuSize) == 72);

inline DpRmStream DpRmSavedStream(unsigned head, unsigned sor, unsigned link,
                                  uint32_t h, uint32_t v, uint32_t watermark, uint32_t linkControl)
{
    DpRmStream stream{};
    stream.head = head;
    stream.sor = sor;
    stream.link = (link == 2);
    stream.enableOverride = 1;
    stream.hBlankSymbols = h & 0xffff;
    stream.vBlankSymbols = v & 0xffffff;
    stream.enhancedFraming = (linkControl & 0x4000) != 0;
    stream.tuSize = 64;
    stream.watermark = watermark & 0x3f;
    return stream;
}

template<typename Control>
bool DpRmRestoreLink(Control control, DpRmCtrl& train, DpRmStream stream, const char*& stage)
{
    stage = "link training";
    if (!control(kRmDpCtrl, &train, sizeof(train)) || train.error) return false;
    stage = "SST stream restore";
    if (!control(kRmDpConfigStream, &stream, sizeof(stream))) return false;
    stage = "stream restored";
    return true;
}

inline uint32_t DpRmRead32(const uint8_t* data)
{
    return uint32_t(data[0]) | uint32_t(data[1]) << 8 |
           uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
}

// rpc_post_event_v17_00 has 32 bytes of fixed storage; the flexible
// notification starts at byte 29 before the ABI's trailing alignment.
inline uint32_t DpRmEventMask(const uint8_t* data, uint32_t bytes, uint32_t client,
                              uint32_t hpd, uint32_t irq, uint32_t* plug = nullptr)
{
    if (plug) *plug = 0;
    if (bytes < 32 || DpRmRead32(data) != client || DpRmRead32(data + 20)) return 0;
    const uint32_t handle = DpRmRead32(data + 4);
    const uint32_t size = DpRmRead32(data + 24);
    if (size != bytes - 32) return 0;
    if (hpd && handle == hpd && size == 8) {
        const uint32_t plugged = DpRmRead32(data + 29);
        if (plug) *plug = plugged;
        return plugged | DpRmRead32(data + 33);
    }
    if (irq && handle == irq && size == 4) return DpRmRead32(data + 29);
    return 0;
}

} // namespace brook::nvdisp
