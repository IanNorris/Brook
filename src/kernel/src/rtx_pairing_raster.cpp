#include "rtx_pairing_raster.h"

#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"
#include "monocypher.h"

namespace brook {

namespace {
// Match the system-memory layer address space of the display CE.
constexpr uint64_t RasterPhysicalLimit=64ull<<30;
constexpr uint64_t PageBytes=4096;
}

bool RtxPairingRaster::Allocate(uint32_t width,uint32_t height)
{
    if(physical_ || !width || !height || width>8192 || height>8192)return false;
    const uint64_t bytes=uint64_t(width)*height*4;
    if(bytes>RtxPairingCePresent::MaxRasterBytes)return false;
    const uint64_t pages=(bytes+PageBytes-1)/PageBytes;
    const auto physical=PmmAllocPagesBelow(pages,RasterPhysicalLimit,MemTag::Device,KernelPid);
    if(!physical)return false;
    crypto_wipe(reinterpret_cast<void*>(PhysToVirt(physical).raw()),pages*PageBytes);
    physical_=physical.raw();
    pages_=pages;
    width_=width;
    height_=height;
    return true;
}

uint32_t* RtxPairingRaster::PaintBuffer()
{
    return physical_ && lease_.Released()
        ? reinterpret_cast<uint32_t*>(PhysToVirt(PhysicalAddress(physical_)).raw()) : nullptr;
}

uint32_t* RtxPairingRaster::PresentingBuffer()
{
    return physical_ && lease_.IsOpaque()
        ? reinterpret_cast<uint32_t*>(PhysToVirt(PhysicalAddress(physical_)).raw()) : nullptr;
}

void RtxPairingRaster::ClearPrepared()
{
    if(auto* pixels=PaintBuffer())crypto_wipe(pixels,pages_*PageBytes);
}

bool RtxPairingRaster::Seal(const nvdisp::PairingCleanRaster& frame,NvCeRect rect)
{
    if(!physical_ || rect.x0<0 || rect.y0<0 || rect.x1<=rect.x0 || rect.y1<=rect.y0 ||
       uint32_t(rect.x1-rect.x0)!=width_ || uint32_t(rect.y1-rect.y0)!=height_)return false;
    return lease_.Begin(frame,physical_,uint64_t(width_)*height_*4,width_*4,rect);
}

bool RtxPairingRaster::Release()
{
    if(!physical_ || !lease_.Released())return false;
    const PhysicalAddress start(physical_);
    crypto_wipe(reinterpret_cast<void*>(PhysToVirt(start).raw()),pages_*PageBytes);
    for(uint64_t page=0;page<pages_;++page)
        PmmFreePage(PhysicalAddress(physical_+page*PageBytes));
    physical_=pages_=0;
    width_=height_=0;
    return true;
}

} // namespace brook
