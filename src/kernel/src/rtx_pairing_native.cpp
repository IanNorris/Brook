#include "rtx_pairing_native.h"

namespace brook {
namespace {
bool Contains(NvCeRect rect,int32_t x,int32_t y)
{
    return x>=rect.x0 && x<rect.x1 && y>=rect.y0 && y<rect.y1;
}
bool Area(NvCeRect rect)
{
    return rect.x0>=0 && rect.x1>rect.x0 && rect.y0>=0 && rect.y1>rect.y0;
}
bool Within(NvCeRect control,NvCeRect raster)
{
    return control.x0>=raster.x0 && control.y0>=raster.y0 &&
           control.x1<=raster.x1 && control.y1<=raster.y1;
}
constexpr uint8_t EnterScanCode=0x1c, EscapeScanCode=0x01;
}

void RtxPairingNativeAction::Prepare(const nvdisp::PairingCleanRaster& frame,NvCeRect confirm,NvCeRect decline)
{
    Reset();
    if(frame.generation<=lastPresentedGeneration_ || !Area(confirm) || !Area(decline) ||
       (confirm.x0<decline.x1 && decline.x0<confirm.x1 &&
        confirm.y0<decline.y1 && decline.y0<confirm.y1))return;
    expected_=frame;
    confirm_=confirm;
    decline_=decline;
}

bool RtxPairingNativeAction::Presented(RtxPairingController& controller,
                                      const RtxPairingVisiblePrompt& receipt,uint64_t now)
{
    if(prompt_ || !(expected_==receipt.Frame()) ||
       !Within(confirm_,receipt.Bounds()) || !Within(decline_,receipt.Bounds()))return false;
    // An unseen key event may still be queued at the observed cutoff.
    if(receipt.Cutoff()>sequence_)sequence_=receipt.Cutoff();
    prompt_=controller.PromptShown(sequence_,now);
    if(!prompt_)return false;
    lastPresentedGeneration_=expected_.generation;
    return true;
}

void RtxPairingNativeAction::PrepareDecline(const nvdisp::PairingCleanRaster& frame,NvCeRect decline)
{
    Reset();
    if(frame.generation<=lastPresentedGeneration_ || !Area(decline))return;
    expected_=frame;
    confirm_={};
    decline_=decline;
}

bool RtxPairingNativeAction::PresentedCode(RtxPairingController& controller,const RtxPairingVisiblePrompt& receipt)
{
    if(prompt_ || confirm_.x1 || !(expected_==receipt.Frame()) || !Within(decline_,receipt.Bounds()) ||
       controller.phase_!=RtxPairingController::Phase::Active || !controller.prompt_)return false;
    if(receipt.Cutoff()>sequence_)sequence_=receipt.Cutoff();
    prompt_=controller.prompt_;
    lastPresentedGeneration_=expected_.generation;
    return true;
}

bool RtxPairingNativeAction::Input(RtxPairingController& controller,const InputEvent& event,
                                  bool localSeat,ReadVisible read,void* context,
                                  uint32_t head,int32_t x,int32_t y,uint64_t now)
{
    if(!localSeat || event.origin!=InputOrigin::LocalDevice || !event.sequence)return false;
    if(event.sequence<=sequence_) {
        ObserveUnshown(event,localSeat);
        return false;
    }
    sequence_=event.sequence;

    const bool key=event.type==InputEventType::KeyRelease || event.type==InputEventType::KeyPress;
    const bool enter=key && event.scanCode==EnterScanCode;
    const bool escape=event.type==InputEventType::KeyPress && event.scanCode==EscapeScanCode;
    const bool click=event.type==InputEventType::MouseButtonDown && event.scanCode==0;
    if(!enter && !escape && !click)return false;
    const bool onPrompt=prompt_ && head==expected_.head && read && expected_==read(context).Frame();
    RtxPairingAction action{};
    if(enter && !confirm_.x1)return false; // the code stage has nothing to confirm
    if(enter) {
        if(event.sequence<=enterSequence_)return false;
        enterSequence_=event.sequence;
        if(!onPrompt && enter_!=Enter::Up)enter_=Enter::UnknownOrHeld;
        if(event.type==InputEventType::KeyRelease) {
            if(enter_==Enter::ArmedSession)action=RtxPairingAction::Confirm;
            if(enter_==Enter::ArmedPersistent)action=RtxPairingAction::ConfirmPersistent;
            enter_=Enter::Up;
        } else if(event.type==InputEventType::KeyPress) {
            if(enter_==Enter::Up) {
                constexpr uint8_t otherMods=INPUT_MOD_CTRL|INPUT_MOD_ALT|INPUT_MOD_ALTGR|INPUT_MOD_SHIFT;
                if(!onPrompt || (event.modifiers&otherMods))enter_=Enter::UnknownOrHeld;
                else if(event.modifiers&INPUT_MOD_SUPER)enter_=Enter::ArmedPersistent;
                else enter_=Enter::ArmedSession;
            }
        }
    }
    if(!onPrompt)return false;
    if(escape)
        action=RtxPairingAction::Decline;
    if(click) {
        if(Contains(confirm_,x,y))action=RtxPairingAction::Confirm;
        else if(Contains(decline_,x,y))action=RtxPairingAction::Decline;
    }
    if(action!=RtxPairingAction::Confirm && action!=RtxPairingAction::ConfirmPersistent &&
       action!=RtxPairingAction::Decline)return false;
    return controller.Apply({action,prompt_,event,true},now);
}

void RtxPairingNativeAction::ObserveUnshown(const InputEvent& event,bool localSeat)
{
    if(!localSeat || event.origin!=InputOrigin::LocalDevice || event.scanCode!=EnterScanCode ||
       event.sequence<=enterSequence_)return;
    if(event.type!=InputEventType::KeyPress && event.type!=InputEventType::KeyRelease)return;
    enterSequence_=event.sequence;
    enter_=event.type==InputEventType::KeyPress?Enter::UnknownOrHeld:Enter::Up;
}

void RtxPairingNativeAction::Reset()
{
    expected_={};
    prompt_=0;
    if(enter_==Enter::ArmedSession || enter_==Enter::ArmedPersistent)enter_=Enter::UnknownOrHeld;
}
} // namespace brook
