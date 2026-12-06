#include "rtx_pairing_raster.h"
#include "memory/physical_memory.h"

#include <cassert>
#include <cstring>

namespace {
alignas(4096) uint8_t pool[8192];
bool unavailable=false;
unsigned allocations=0, freed=0;
}

namespace brook {
PhysicalAddress PmmAllocPagesBelow(uint64_t pages,uint64_t limit,MemTag tag,uint16_t pid,PmmOwner)
{
    assert(pages && pages<=2 && limit==(64ull<<30) && tag==MemTag::Device && pid==KernelPid);
    if(unavailable)return {};
    ++allocations;
    return PhysicalAddress(reinterpret_cast<uint64_t>(pool));
}
void PmmFreePage(PhysicalAddress frame)
{
    assert(frame.raw()==reinterpret_cast<uint64_t>(pool)+freed*4096);
    ++freed;
    for(unsigned i=0;i<4096*freed;++i)assert(!pool[i]);
}
}

extern "C" void crypto_wipe(void* memory,size_t bytes) { std::memset(memory,0,bytes); }

namespace {
struct Flip {
    uint32_t head=1;
    uint64_t policyRoute=7;
    bool latched=false;
    brook::nvdisp::PairingCleanRaster clean{};
    int Present(int8_t) { return 0; }
    int PresentPairingRaster(int8_t,const brook::nvdisp::PairingCleanRaster& marker,
                             uint64_t owner,bool opaque) {
        assert(opaque && owner==marker.owner);
        return Present(0);
    }
    int PresentPairingClean(int8_t,const brook::nvdisp::PairingCleanRaster& marker,uint64_t owner) {
        assert(marker.owner==owner);
        clean=marker;
        return 0;
    }
    bool PairingRetired(const brook::nvdisp::PairingCleanRaster& marker,uint64_t owner,bool connected) {
        return connected && latched && marker.owner==owner && marker==clean;
    }
};
}

int main()
{
    using namespace brook;
    RtxPairingRaster raster;
    std::memset(pool,0xa5,sizeof(pool));
    assert(!raster.Release() && !raster.PaintBuffer());
    assert(!raster.Allocate(0,5) && !raster.Allocate(8192,8192) && !allocations);
    unavailable=true;
    assert(!raster.Allocate(64,17) && !raster.PaintBuffer());
    unavailable=false;
    assert(raster.Allocate(64,17) && allocations==1 && !raster.Allocate(64,17));
    auto* pixels=raster.PaintBuffer();
    assert(reinterpret_cast<void*>(pixels)==pool);
    for(auto byte:pool)assert(!byte);
    pixels[0]=0x43211234;
    pixels[64*17-1]=0xff123456;

    const nvdisp::PairingCleanRaster first{11,5,19,7,1};
    assert(!raster.Seal(first,{2,3,67,20}));
    assert(raster.Seal(first,{2,3,66,20}) && !raster.PaintBuffer() && !raster.Release());
    auto& lease=raster.Lease();
    NvCeJob base{};
    base.video_src=0x1200000;
    base.video_pitch=512;
    base.dst_vram=0x4400000;
    base.dst_pitch=512;
    base.width=128;
    base.height=30;
    const RtxPairingCeTarget target{first,6,base.dst_vram,2,base.dst_pitch,base.width,base.height};
    const auto* job=lease.Reserve(base,target,true);
    assert(job && job->layer_phys==reinterpret_cast<uint64_t>(pool) && !base.layer_phys);
    assert(lease.NoteKick(1,10));
    Flip flip;
    assert(!lease.CompleteAndQueue(target,10,-1,false,11,flip));
    assert(!raster.Release() && !raster.PaintBuffer() && !freed);
    assert(lease.Dismiss(5,20) && lease.ConfirmCeReset() && !raster.Release());
    auto clean=target;
    clean.raster.scene=20;
    ++clean.channel;
    job=lease.Reserve(base,clean,true);
    assert(job && !job->layer_phys && lease.NoteKick(1,11));
    assert(lease.CompleteAndQueue(clean,11,1,true,11,flip));
    assert(!lease.RetireIfClean(flip,11,true) && !raster.Release());
    flip.latched=true;
    assert(!lease.RetireIfClean(flip,11,false) && !raster.Release());
    assert(lease.RetireIfClean(flip,11,true) && raster.Release() && freed==2);
    assert(!raster.Release() && !raster.PaintBuffer());
}
