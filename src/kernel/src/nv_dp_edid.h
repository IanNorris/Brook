#pragma once
#include "nv_dp_link_watch.h"

namespace brook::nvdisp {

struct DpEdidRead {
    const char* stage = "not-read";
    uint32_t block = 0;
    int error = 0;
    uint64_t hash = 0;
    bool Valid() const { return !stage; }
};

// AUX is shared with scanout. Give a slow EDID several times the normal
// transfer time, while capping how long it can occupy the shared lock.
template<typename Aux, typename Clock>
DpEdidRead ReadDpEdid(Aux& aux, Clock nowUs, uint8_t* baseBlock = nullptr)
{
    constexpr uint32_t i2cWriteMot = 4, i2cReadMot = 5, i2cReadStop = 1;
    constexpr uint32_t edidAddress = 0x50, segmentAddress = 0x30;
    constexpr unsigned maxBlocks = 8;
    constexpr uint64_t budgetUs = 32000;
    const uint64_t start = nowUs();
    uint64_t hash = 0xcbf29ce484222325ull;
    unsigned blocks = 1;
    for (unsigned block = 0; block < blocks; ++block) {
        uint8_t data[128]{};
        DpEdidRead result{};
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            result = {nullptr, block, 0, 0};
            auto transfer = [&](const char* stage, uint32_t request, uint32_t address,
                                uint8_t* data, uint32_t& size) {
                if (nowUs() - start >= budgetUs) {
                    result.stage = "budget";
                    return;
                }
                result.error = aux.Xfer(request, address, data, size, 3);
                if (result.error) result.stage = stage;
            };
            uint32_t size = 1;
            if (block >= 2) {
                uint8_t segment = uint8_t(block / 2);
                transfer("segment", i2cWriteMot, segmentAddress, &segment, size);
            }
            uint8_t offset = uint8_t((block & 1u) * sizeof(data));
            size = 1;
            if (result.Valid()) transfer("offset", i2cWriteMot, edidAddress, &offset, size);
            for (uint32_t pos = 0; result.Valid() && pos < sizeof(data); pos += size) {
                size = sizeof(data) - pos;
                if (size > 16) size = 16;
                transfer("read", i2cReadMot, edidAddress, data + pos, size);
                if (result.Valid() && !size) result.stage = "empty-read";
            }
            // End MOT even on a failed read; an address-only stop can itself
            // NACK, and doesn't change whether the returned block was valid.
            size = 0;
            (void)aux.Xfer(i2cReadStop, edidAddress, nullptr, size, 1);
            if (nowUs() - start >= budgetUs) return {"budget", block, 0, 0};
            if (result.Valid() && !DpEdidBlockValid(data, block == 0))
                result.stage = "header-or-checksum";
            if (result.Valid()) break;
        }
        if (!result.Valid()) return result;
        if (!block) {
            if (baseBlock)
                for (unsigned i = 0; i < sizeof(data); ++i) baseBlock[i] = data[i];
            blocks += data[126];
            if (blocks > maxBlocks) return {"extension-limit", block, 0, 0};
        }
        for (const uint8_t byte : data) hash = (hash ^ byte) * 0x100000001b3ull;
    }
    return {nullptr, blocks - 1, 0, hash};
}

} // namespace brook::nvdisp
