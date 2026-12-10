#pragma once

#include "rtx_pairing_controller.h"
#include "rtx_pairing_nv_lease.h"

namespace brook {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
class RtxPairingNativeAction {
public:
    // These rectangles are the native raster's head-local controls. A new
    // layout or re-present of another prompt must use a fresh frame generation.
    void Prepare(const nvdisp::PairingCleanRaster& frame,NvCeRect confirm,NvCeRect decline);
    bool Presented(RtxPairingController& controller,const RtxPairingVisiblePrompt& receipt,uint64_t now);
    // The code stage of an already confirmed request: decline only. Enter
    // and clicks outside the decline control do nothing.
    void PrepareDecline(const nvdisp::PairingCleanRaster& frame,NvCeRect decline);
    bool PresentedCode(RtxPairingController& controller,const RtxPairingVisiblePrompt& receipt);
    using ReadVisible=RtxPairingVisiblePrompt(*)(void*);
    bool Input(RtxPairingController& controller,const InputEvent& event,bool localSeat,
               ReadVisible read,void* context,
               uint32_t head,int32_t x,int32_t y,uint64_t now);
    void ObserveUnshown(const InputEvent& event,bool localSeat);
    void Reset();

private:
    enum class Enter { UnknownOrHeld, Up, ArmedSession, ArmedPersistent };
    nvdisp::PairingCleanRaster expected_{};
    NvCeRect confirm_{}, decline_{};
    uint64_t prompt_=0, sequence_=0, enterSequence_=0, lastPresentedGeneration_=0;
    Enter enter_=Enter::Up;
};
#endif
} // namespace brook
