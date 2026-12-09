#pragma once

#include "rtx_pairing_ce_present.h"
#include "rtx_neutral_refresh.h"

namespace brook {

#if defined(BROOK_RTX_PAIRING_RUNTIME)
class RtxPairingVisiblePrompt {
    friend class RtxPairingNvLease;
    nvdisp::PairingCleanRaster frame_{};
    uint64_t cutoff_=0;
    NvCeRect bounds_{};
public:
    const nvdisp::PairingCleanRaster& Frame() const { return frame_; }
    uint64_t Cutoff() const { return cutoff_; }
    NvCeRect Bounds() const { return bounds_; }
};

// Called with the present lock held. The trusted controller must keep its
// private pinned raster resident until Released() becomes true. Runtime
// creation and attachment are separate from this presentation path.
class RtxPairingNvLease {
    friend class RtxPairingRaster;
    enum class Phase { Idle, Opaque, Cleaning };
    Phase phase_=Phase::Idle, submitted_=Phase::Idle;
    nvdisp::PairingCleanRaster frame_{}, cleanFront_{};
    RtxNeutralFrame cleanupMark_{};
    RtxPairingCePresent copy_{};
    uint64_t physical_=0, bytes_=0;
    uint32_t stride_=0;
    bool everReserved_=false;
    NvCeRect rect_{};

#if defined(BROOK_RTX_PAIRING_INERT_TEST)
public: // Synthetic backing in the NV driver host fixture.
#endif
    bool Begin(const nvdisp::PairingCleanRaster& frame,uint64_t physical,
               uint64_t bytes,uint32_t stride,NvCeRect rect) {
        if(phase_!=Phase::Idle || !frame.owner || !frame.generation || !frame.scene ||
           !frame.route || frame.head>=2 || !physical || !bytes || !stride) return false;
        frame_=frame;
        physical_=physical;
        bytes_=bytes;
        stride_=stride;
        rect_=rect;
        everReserved_=false;
        phase_=Phase::Opaque;
        return true;
    }

public:
    RtxPairingNvLease()=default;
    RtxPairingNvLease(const RtxPairingNvLease&)=delete;
    RtxPairingNvLease& operator=(const RtxPairingNvLease&)=delete;

    // Rollback is only for a sealed, unpublished layer. Reserving a CE
    // job makes later ownership depend on the normal clean retirement path.
    bool CancelUnsubmitted(uint64_t generation) {
        if(phase_!=Phase::Opaque || generation!=frame_.generation || everReserved_ || copy_.Held())
            return false;
        phase_=Phase::Idle;
        frame_={};
        physical_=bytes_=0;
        stride_=0;
        return true;
    }

    bool Dismiss(uint64_t generation,uint64_t cleanScene) {
        if(phase_!=Phase::Opaque || frame_.generation!=generation || cleanScene<=frame_.scene)
            return false;
        frame_.scene=cleanScene;
        phase_=Phase::Cleaning;
        return true;
    }

    const NvCeJob* Reserve(const NvCeJob& job,const RtxPairingCeTarget& target,bool connected) {
        if(phase_==Phase::Idle || !(target.raster==frame_))return nullptr;
        // No renderer buffer may contain private pixels. The only source of
        // the layer command is the held kernel raster, never the incoming job.
        const bool accepted=phase_==Phase::Opaque
            ? copy_.Prepare(job,target,connected,physical_,bytes_,stride_,rect_)
            : copy_.Prepare(job,target,connected);
        if(!accepted)return nullptr;
        everReserved_=true;
        submitted_=phase_;
        return copy_.ReservedJob();
    }

    bool NoteKick(int result,uint32_t ticket) { return copy_.NoteKick(result,ticket); }

    template<class Flipper>
    bool CompleteAndQueue(const RtxPairingCeTarget& current,uint32_t ticket,int result,bool connected,
                          uint64_t currentOwner,Flipper& flip,const RtxNeutralFrame* neutral=nullptr) {
        nvdisp::PairingCleanRaster clean{};
        if(!copy_.Complete(current,ticket,result,connected,clean) || submitted_!=phase_ ||
           !(frame_==current.raster) || currentOwner!=frame_.owner || flip.head!=frame_.head ||
           flip.policyRoute!=frame_.route) return false;
        // Both jobs filled the complete reserved destination; only the
        // no-layer result may prove removal of the previous protected front.
        if(clean.generation) {
            if(flip.PresentPairingClean(int8_t(current.slot),clean,currentOwner,neutral)<0)return false;
            cleanFront_=clean;
            cleanupMark_=neutral?*neutral:RtxNeutralFrame{};
            return true;
        }
        return flip.PresentPairingRaster(int8_t(current.slot),frame_,currentOwner,true)>=0;
    }

    template<class Flipper,class Sequence>
    RtxPairingVisiblePrompt VisiblePrompt(const Flipper& flip,uint64_t owner,bool connected,
                                          Sequence latestInput) const {
        RtxPairingVisiblePrompt receipt{};
        if(phase_==Phase::Opaque && flip.PairingOnFront(frame_,owner,connected,true)) {
            receipt.frame_=frame_;
            receipt.cutoff_=latestInput();
            receipt.bounds_=rect_;
        }
        return receipt;
    }

    template<class Flipper>
    bool CleanRetired(Flipper& flip,uint64_t owner,bool connected,const RtxNeutralFrame* mark=nullptr) {
        if(phase_!=Phase::Cleaning || copy_.Held() || !(cleanFront_==frame_) ||
           !flip.PairingRetired(cleanFront_,owner,connected))return false;
        return !mark || (cleanupMark_==*mark && flip.NeutralOnFront(*mark,owner,connected));
    }

#if !defined(BROOK_RTX_PAIRING_INERT_TEST) && !defined(BROOK_HOST_TEST)
private:
#endif
    friend bool NvGlassWithNeutralFronts(const RtxNeutralFrame (&)[2],uint32_t,
                                       bool(*)(void*),void*,RtxPairingNvLease* const*);
    // Only after checking all heads under the presentation lock.
    void FinishCleanRetirement() {
        phase_=Phase::Idle;
        physical_=bytes_=0;
        stride_=0;
        cleanFront_={};
        cleanupMark_={};
    }

#if defined(BROOK_RTX_PAIRING_INERT_TEST) || defined(BROOK_HOST_TEST)
    template<class Flipper>
    bool RetireIfClean(Flipper& flip,uint64_t owner,bool connected) {
        if(!CleanRetired(flip,owner,connected))return false;
        FinishCleanRetirement();
        return true;
    }
#endif

public:
    bool IsOpaque() const { return phase_==Phase::Opaque; }
    bool CleanSubmitted() const { return phase_==Phase::Cleaning && cleanFront_==frame_; }
    bool Released() const { return phase_==Phase::Idle && !copy_.Held(); }
    bool ConfirmCeReset() { return copy_.ConfirmReset(); }
    const nvdisp::PairingCleanRaster& Frame() const { return frame_; }

    // Renderer-loss recovery. A dismissed lease whose renderer died can be
    // rebound to the successor for cleanup only. The private raster stays
    // pinned and no copy may be outstanding. A clean proof made by the
    // departed renderer is discarded: retirement needs the successor's own
    // clean CE copy, its neutral front and the usual LOADV on every head.
    bool CanAdoptCleanup(uint64_t departed,uint64_t successor) const {
        return phase_==Phase::Cleaning && !copy_.Held() && departed && successor &&
               departed!=successor && frame_.owner==departed;
    }
    bool AdoptCleanup(uint64_t departed,uint64_t successor) {
        if(!CanAdoptCleanup(departed,successor))return false;
        frame_.owner=successor;
        cleanFront_={};
        cleanupMark_={};
        return true;
    }
};
#endif

} // namespace brook
