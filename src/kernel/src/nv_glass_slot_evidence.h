#pragma once
#include <stdint.h>
#include "nv_arm_observation.h"

namespace brook {

// Captured only at the existing per-head no-back marker, while AUX is held.
// Emit after unlock. Join rows by (boot, h, g, e, t), never by position.
struct NvGlassSlotEvidence {
    uint64_t ns=0;
    uint32_t nbuf, loadv, lastLoadv, retiredLoadv, armLoadv;
    int front, armed, retired, queued, excluded;
    bool armMatch, armLoadvSure;
    uint32_t kickLoadv, armLine, vtotal, vblankStart, frameUs;
    uint32_t completes, lastLatchLine, lastLatUs;
    NvArmObservation proof{};

    template<class Print>
    void Emit(Print print, uint32_t head, uint32_t generation, uint64_t epoch) const
    {
        // Retain the long serial record verbatim. At high counters its newline
        // can miss KPrintf's 256-byte overlay stage, so explicitly start a line.
        print("desktop-backpressure: stage=select_scanout_slot head=%u generation=%u frame_epoch=%lu t_ns=%lu "
              "slots=%u front=%d armed=%d retired=%d queued=%d excluded=%d "
              "loadv=%u last_loadv=%u retired_loadv=%u arm_loadv=%u arm_match=%u arm_loadv_sure=%u\n",
              head,generation,epoch,ns,nbuf,front,armed,retired,queued,excluded,
              loadv,lastLoadv,retiredLoadv,armLoadv,unsigned(armMatch),unsigned(armLoadvSure));
        // l = now, last promotion, retirement, ARM observation. Ignore the
        // last two counters when the corresponding slot / proof is absent.
        print("\nND_SLOT h=%u g=%u e=%lu t=%lu n=%u f=%d a=%d r=%d q=%d x=%d "
              "l=%u,%u,%u,%u m=%u s=%u\n",head,generation,epoch,ns,
              nbuf,front,armed,retired,queued,excluded,loadv,lastLoadv,retiredLoadv,
              armLoadv,unsigned(armMatch),unsigned(armLoadvSure));
        // k,a are the latest kick counter and post-probe ARM line. With a
        // pending ARM they describe a DIFFERENT flip from c,l,d (last
        // observed completion sequence, raster line and observed latency).
        print("ND_PHASE h=%u g=%u e=%lu t=%lu k=%u a=%u v=%u b=%u u=%u c=%u l=%u d=%u\n",
              head,generation,epoch,ns,kickLoadv,armLine,vtotal,vblankStart,frameUs,
              completes,lastLatchLine,lastLatUs);
        // p = pre-PUT clock. u,x,m = probe end, last failed proof and first
        // matching proof offsets from p in us. l = counter at m. d = gap
        // entering the completion poll. Missing x/m/d = UINT32_MAX.
        if (proof.Current(generation,armed>=0,retired>=0,completes)) {
            print("ND_ARM h=%u g=%u e=%lu t=%lu p=%lu u=%u x=%u m=%u l=%u d=%u\n",
                  head,generation,epoch,ns,proof.putUs,proof.probeUs,proof.missUs,
                  proof.matchUs,proof.matchLoadv,proof.completionGapUs);
            if (proof.probeMiss)
                print("ND_MISS h=%u g=%u e=%lu t=%lu p=%lu j=%u i=%u f=%u\n",
                      head,generation,epoch,ns,proof.putUs,proof.sequence,
                      unsigned(proof.probeMiss),unsigned(proof.pollMiss));
        }
    }
};

} // namespace brook
