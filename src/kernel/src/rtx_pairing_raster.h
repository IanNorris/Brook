#pragma once

#include "rtx_pairing_nv_lease.h"

namespace brook {

#if defined(BROOK_RTX_PAIRING_RUNTIME)

// The compositor owns this object for its lifetime. There is deliberately no
// destructor that could free a raster while a poisoned channel holds DMA.
class RtxPairingRaster {
    RtxPairingNvLease lease_{};
    uint64_t physical_=0, pages_=0;
    uint32_t width_=0, height_=0;

public:
    RtxPairingRaster()=default;
    RtxPairingRaster(const RtxPairingRaster&)=delete;
    RtxPairingRaster& operator=(const RtxPairingRaster&)=delete;

    bool Allocate(uint32_t width,uint32_t height);
    // Private paint before sealing. The compositor must not retain this
    // pointer after Seal; it is never mapped or returned to userspace.
    uint32_t* PaintBuffer();
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    void ClearPrepared();
    bool Seal(const nvdisp::PairingCleanRaster& frame,NvCeRect rect);
    RtxPairingNvLease& Lease() { return lease_; }
    const RtxPairingNvLease& Lease() const { return lease_; }
    bool Release();
};

#endif

} // namespace brook
