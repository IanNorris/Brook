#pragma once

#include "input.h"
#include "nv_ce_present_api.h"

namespace brook {

inline bool RtxPairingFixtureOptIn(const char (&text)[3],int64_t bytes)
{
    return bytes==2 && text[0]=='1' && text[1]=='\n';
}

class RtxPairingFixtureInput {
public:
    void Initialize(uint64_t cutoff) { cutoff_=cutoff; }

    bool Receipt(const InputEvent& event,bool localSeat)
    {
        constexpr uint8_t modifiers=INPUT_MOD_CTRL | INPUT_MOD_ALT;
        constexpr uint8_t extra=INPUT_MOD_SUPER | INPUT_MOD_LSHIFT | INPUT_MOD_RSHIFT | INPUT_MOD_ALTGR;
        if(!localSeat || event.origin!=InputOrigin::LocalDevice ||
           event.sequence<=cutoff_ || event.scanCode!=0x43)return false;
        cutoff_=event.sequence;
        const bool chord=(event.modifiers&modifiers)==modifiers && !(event.modifiers&extra);
        if(event.type==InputEventType::KeyPress) {
            held_|=chord;
        } else if(event.type==InputEventType::KeyRelease) {
            const bool request=held_ && chord;
            held_=false;
            return request;
        }
        return false;
    }

private:
    uint64_t cutoff_=0;
    bool held_=false;
};

inline bool RtxPairingFixtureSeatAction(bool enabled,RtxPairingFixtureInput& input,
                                       const InputEvent& event,bool localSeat)
{
    return enabled && input.Receipt(event,localSeat);
}

inline bool RtxPairingFixtureLayer(uint32_t width,uint32_t height,NvCeRect& rect)
{
    constexpr int32_t w=512, h=192;
    if(width<640 || height<320 || width>8192 || height>8192)return false;
    const int32_t x=int32_t(width-w)/2,y=int32_t(height-h)/2;
    rect={x,y,x+w,y+h};
    return true;
}

} // namespace brook
