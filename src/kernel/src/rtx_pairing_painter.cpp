#include "rtx_pairing_painter.h"

#include "chrome_style.h"
#include "debug_pairing_sheet.h"
#include "rtx_pairing_panel.h"

namespace brook {
namespace {
template<size_t N>
bool CompleteField(const char (&field)[N])
{
    return field[0] && !field[N-1];
}

template<size_t N>
void Wipe(char (&bytes)[N])
{
    volatile char* out=bytes;
    for(size_t i=0;i<N;++i)out[i]=0;
}

using Style=RtxPairingPanelStyle;
using Font=ChromeFont;
using Storage=ChromeListStorage<40,1024>;

void Centered(ChromeDisplayList& dl,const ChromeStyle& style,DesktopRect r,const char* text,Font font,uint32_t color)
{
    if(!text || !*text)return;
    int x=r.x;
    const int width=style.TextWidth(text,font);
    if(width<r.w)x+=(r.w-width)/2;
    dl.Text(font,x,r.y,text,color,r.x+r.w-x);
}

void Button(ChromeDisplayList& dl,const ChromeStyle& style,DesktopRect r,const char* text,bool focused)
{
    if(!r.w || !text)return;
    const unsigned radius=unsigned(style.metrics->pixels(Style::ButtonRadius));
    const int edge=focused?style.metrics->pixels(2):1;
    dl.MaterialRect(r,focused?Style::ButtonFocus:Style::ButtonEdge,radius);
    dl.MaterialRect({r.x+edge,r.y+edge,r.w-2*edge,r.h-2*edge},Style::Background,
                    radius>unsigned(edge)?radius-unsigned(edge):0);
    r.y+=(r.h-style.Line(Font::Body))/2;
    Centered(dl,style,r,text,Font::Body,Style::Text);
}

// The shared frame of both stages: opaque panel, protected stripe, title.
void Frame(ChromeDisplayList& dl,const ChromeStyle& style,const RtxPairingPanelLayout& layout,const char* title)
{
    dl.Fill(0,0,layout.width,layout.height,Style::Background);
    dl.Fill(0,0,layout.width,style.metrics->pixels(Style::StripeHeight),Style::Stripe);
    dl.Text(Font::Hero,layout.title.x,layout.title.y,title,Style::Text,layout.title.w);
}

void SplitWords(const char* words,const ChromeStyle& style,int width,char (&first)[97],char (&second)[97])
{
    size_t length=0;
    while(length<sizeof(first)-1 && words[length])++length;
    size_t split=length;
    if(style.TextWidth(words,Font::Hero)>width) {
        size_t best=length;
        for(size_t i=1;i<length;++i) {
            if(words[i]!=' ')continue;
            const size_t distance=i>length/2?i-length/2:length/2-i;
            if(distance<best) {
                best=distance;
                split=i;
            }
        }
    }
    __builtin_memcpy(first,words,split);
    if(split<length)__builtin_memcpy(second,words+split+1,length-split-1);
}
} // namespace

bool RtxPairingPaintConsent(RtxPairingRaster& raster,const ChromeStyle& style)
{
    auto* pixels=raster.PaintBuffer();
    if(!pixels || !style.metrics || !style.fonts)return false;
    raster.ClearPrepared();
    const auto layout=RtxPairingLayoutPanel(RtxPairingPanelKind::Consent,raster.Width(),raster.Height(),
                                            *style.metrics,0);
    if(!layout.width)return false;
    const ChromeTarget target{pixels,raster.Width(),raster.Width(),raster.Height()};
    Storage storage{};
    auto dl=ChromeListOn(storage);
    Frame(dl,style,layout,Style::ConsentTitle);
    const int line=style.metrics->pixels(Style::BodyLine);
    dl.Text(Font::Body,layout.body.x,layout.body.y,Style::ConsentLine1,Style::Secondary,layout.body.w);
    dl.Text(Font::Body,layout.body.x,layout.body.y+line,Style::ConsentLine2,Style::Secondary,layout.body.w);
    dl.Text(Font::Body,layout.body.x,layout.body.y+2*line,Style::ConsentPersistent,Style::Secondary,layout.body.w);
    Button(dl,style,layout.secondary,Style::ConsentDecline,false);
    Button(dl,style,layout.primary,Style::ConsentConfirm,true);
    ChromeExecute(dl,target,*style.fonts);
    return true;
}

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
    const auto layout=RtxPairingLayoutPanel(RtxPairingPanelKind::Code,width,height,*style.metrics,qr.Modules());
    if(!layout.module) {
        qr.Clear();
        return false;
    }

    // The full CE layer is opaque. There is no backdrop or destination map.
    const ChromeTarget target{pixels,width,width,height};
    Storage storage{};
    auto dl=ChromeListOn(storage);
    Frame(dl,style,layout,Style::CodeTitle);
    char first[97]{}, second[97]{}, endpoint[38]{}, countdown[24]{};
    SplitWords(view.words,style,layout.words.w,first,second);
    const int wordsLine=style.metrics->pixels(Style::WordsLine);
    Centered(dl,style,layout.words,first,Font::Hero,Style::Text);
    Centered(dl,style,{layout.words.x,layout.words.y+wordsLine,layout.words.w,wordsLine},second,Font::Hero,Style::Text);
    unsigned n=0;
    while(n<22 && view.address[n]) {
        endpoint[n]=view.address[n];
        ++n;
    }
    endpoint[n++]=' ';
    endpoint[n++]=' ';
    for(unsigned i=0;i<8 && view.fingerprint[i];++i) {
        if(i==4)endpoint[n++]='-';
        endpoint[n++]=view.fingerprint[i];
    }
    Centered(dl,style,layout.address,endpoint,Font::Label,Style::Secondary);
    // The first value; RtxPairingPaintCountdown repaints this rectangle on
    // the sealed panel while it is shown.
    PairingCountdownText(countdown,PairingCountdownSeconds(view.expiryMs,now));
    dl.Text(Font::Body,layout.countdown.x,layout.countdown.y+(layout.countdown.h-style.Line(Font::Body))/2,
            countdown,Style::Secondary,layout.countdown.w);
    Button(dl,style,layout.secondary,Style::CodeDecline,false);
    ChromeExecute(dl,target,*style.fonts);

    const int margin=layout.module*int(PairingQrQuietModules);
    const int x=layout.qr.x+margin, y=layout.qr.y+margin;
    ChromeFillRect(target,layout.qr.x,layout.qr.y,layout.qr.w,layout.qr.h,Style::QrLight);
    for(unsigned row=0;row<qr.Modules();++row) {
        unsigned col=0;
        while(col<qr.Modules()) {
            if(!qr.Dark(col,row)) {
                ++col;
                continue;
            }
            const unsigned start=col++;
            while(qr.Dark(col,row))++col;
            ChromeFillRect(target,x+int(start)*layout.module,y+int(row)*layout.module,
                           int(col-start)*layout.module,layout.module,Style::QrDark);
        }
    }
    qr.Clear();
    Wipe(storage.text);
    Wipe(first);
    Wipe(second);
    Wipe(endpoint);
    Wipe(countdown);
    return true;
}
bool RtxPairingPaintCountdown(RtxPairingRaster& raster,const RtxPairingCaptureFence& capture,
                              RtxPairingPaintIdentity identity,const debug_pairing::LocalView& view,
                              const ChromeStyle& style,uint64_t now)
{
    auto* pixels=raster.PresentingBuffer();
    if(!pixels || !capture.Holds(identity.guard,true) || !identity.state || !identity.code ||
       identity.state!=view.stateGeneration || identity.code!=view.codeGeneration ||
       view.expiryMs<=now || !style.metrics || !style.fonts || !CompleteField(view.qr))return false;
    // The layout depends on the QR size, exactly as in the full paint.
    size_t count=0;
    while(view.qr[count])++count;
    PairingQr qr{};
    if(!qr.Encode(reinterpret_cast<const uint8_t*>(view.qr),count))return false;
    const uint32_t width=raster.Width(), height=raster.Height();
    const auto layout=RtxPairingLayoutPanel(RtxPairingPanelKind::Code,width,height,*style.metrics,qr.Modules());
    qr.Clear();
    const auto box=layout.countdown;
    if(!layout.module || box.x<0 || box.y<0 || box.w<=0 || box.h<=0 ||
       uint32_t(box.x+box.w)>width || uint32_t(box.y+box.h)>height)return false;
    // A target over just this rectangle of the presenting raster: nothing
    // outside it (QR, words, fingerprint) is touched.
    // Panel coordinates as in the full paint, clipped by the target.
    ChromeTarget target{pixels+uint64_t(box.y)*width+uint32_t(box.x),width,uint32_t(box.w),uint32_t(box.h)};
    target.originX=box.x;
    target.originY=box.y;
    Storage storage{};
    auto dl=ChromeListOn(storage);
    char countdown[24]{};
    PairingCountdownText(countdown,PairingCountdownSeconds(view.expiryMs,now));
    dl.Fill(box.x,box.y,box.w,box.h,Style::Background);
    dl.Text(Font::Body,box.x,box.y+(box.h-style.Line(Font::Body))/2,countdown,Style::Secondary,box.w);
    ChromeExecute(dl,target,*style.fonts);
    Wipe(storage.text);
    Wipe(countdown);
    return true;
}
} // namespace brook
