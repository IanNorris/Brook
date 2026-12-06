#include "rtx_pairing_painter.h"

#include "chrome_style.h"
#include "debug_pairing_sheet.h"

namespace brook {
namespace {
template<size_t N>
bool CompleteField(const char (&field)[N])
{
    return field[0] && !field[N-1];
}
} // namespace

bool RtxPairingPaintCheckedView(RtxPairingRaster& raster,const RtxPairingCaptureFence& capture,
                                RtxPairingPaintIdentity identity,const debug_pairing::LocalView& view,
                                const ChromeStyle& style,uint64_t now)
{
    auto* pixels=raster.PaintBuffer();
    if(!pixels)return false;
    raster.ClearPrepared();
    if(!capture.Holds(identity.guard,true) || !identity.state || !identity.code ||
       identity.state!=view.stateGeneration || identity.code!=view.codeGeneration ||
       view.expiryMs<=now || !style.metrics || !style.fonts ||
       !CompleteField(view.words) || !CompleteField(view.qr) ||
       !CompleteField(view.address) || !CompleteField(view.fingerprint))return false;

    size_t count=0;
    while(view.qr[count])++count; // termination was validated above
    PairingQr qr{};
    if(!qr.Encode(reinterpret_cast<const uint8_t*>(view.qr),count))return false;
    const uint32_t width=raster.Width(), height=raster.Height();
    const auto layout=LayoutPairingSheet(width,height,*style.metrics,qr.Modules());
    if(!layout.qr.w) {
        qr.Clear();
        return false;
    }

    const ChromeTarget target{pixels,width,width,height};
    // The full CE layer is opaque. There is no backdrop or destination map.
    ChromeFillRect(target,0,0,int(width),int(height),style.P().launcher | 0xff000000u);
    DrawPairingSheet(layout,{"Pair with Mission Control",nullptr,view.words,view.address,view.fingerprint,
                            nullptr,"Esc to cancel",PairingCountdownSeconds(view.expiryMs,now),false},
                     &qr,style,target);
    qr.Clear();
    return true;
}
} // namespace brook
