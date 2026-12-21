#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "cursor_artwork.h"
using namespace brook;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x); std::abort(); } } while (0)
int main()
{
    static CursorImage source, first, next;
    source.pixels[0]=0x00abcdef;
    source.pixels[1]=0x01000000;
    CHECK(!CursorPixelsHaveAlpha(source.pixels,1,1));
    CHECK(CursorPixelsHaveAlpha(source.pixels,2,1));
    FillCursorArtwork(CursorShape::Arrow,64,source);
    first=next=source;
    PaintCursorBusy(first,64,0,0xff00ddaa);
    PaintCursorBusy(next,64,100,0xff00ddaa);
    CHECK(first.width==source.width && first.height==source.height);
    CHECK(first.hotX==source.hotX && first.hotY==source.hotY);
    CHECK(std::memcmp(first.pixels,next.pixels,sizeof(first.pixels))!=0);
    for (uint32_t i=0; i<CursorCapacity*CursorCapacity; ++i)
        if (source.pixels[i]>>24) CHECK(first.pixels[i]==source.pixels[i]);
    static HardwareCursorImage packed;
    CHECK(PackHardwareCursor(first,packed) && packed.width==64 && packed.height==64);
    CHECK(packed.hotX==first.hotX && packed.hotY==first.hotY);
    const uint32_t mark=20*CursorCapacity+15;
    CHECK(first.pixels[mark] && packed.pixels[20*HardwareCursorCapacity+15]==first.pixels[mark]);
    // The same attached client cursor updates twice without a new buffer,
    // preserving the hotspot, alpha, aspect and the hardware-plane limit.
    static CursorImage client, scaled;
    client.width=24; client.height=12; client.hotX=6; client.hotY=3; client.pixels[0]=0xffffffff;
    ResizeClientCursor(client,48,scaled);
    CHECK(scaled.width==48 && scaled.height==24 && scaled.hotX==12 && scaled.hotY==6);
    CHECK(scaled.pixels[0]==0xffffffff && PackHardwareCursor(scaled,packed));
    ResizeClientCursor(client,96,scaled);
    CHECK(scaled.width==96 && scaled.height==48 && scaled.hotX==24 && scaled.hotY==12);
    CHECK(scaled.pixels[0]==0xffffffff && !PackHardwareCursor(scaled,packed));
    ResizeClientCursor(client,32,scaled);
    CHECK(scaled.width==32 && scaled.height==16 && scaled.hotX==8 && scaled.hotY==4);
    CHECK(scaled.pixels[0]==0xffffffff && PackHardwareCursor(scaled,packed));
    client.pixels[0]=0;
    ResizeClientCursor(client,96,scaled);
    CHECK(!CursorPixelsHaveAlpha(scaled.pixels,scaled.width,scaled.height));
    client.width=1;client.height=1;client.hotX=0;client.hotY=0;
    ResizeClientCursor(client,128,scaled);
    CHECK(scaled.width==1 && scaled.height==1 && !scaled.pixels[0]);
    // The busy arrow at 128 px fills its whole image with the tip near the
    // top-left corner: the composed frame grows left and up for the ring
    // (Ian, 19 Dec: the ring was clipped there) and stays inside its canvas.
    static CursorImage busy128;
    FillCursorArtwork(CursorShape::Arrow,128,busy128);
    PaintCursorBusy(busy128,128,700,0xff00ddaa);
    CHECK(busy128.width==128 && busy128.height==128);
    CHECK(!PackHardwareCursor(busy128,packed));
    static struct Guarded {uint64_t before=0x12345678;CursorFrame cursor;uint64_t after=0x87654321;} bounds;
    ComposeCursorFrame(busy128,1,128,bounds.cursor);
    CHECK(bounds.cursor.width<=CursorFrameCapacity && bounds.cursor.height<=CursorFrameCapacity);
    CHECK(bounds.cursor.width>128 && bounds.cursor.height>128 && !PackHardwareCursor(bounds.cursor,packed));
    {
        const int32_t hx=bounds.cursor.hotX,hy=bounds.cursor.hotY;
        const auto at=[&](int32_t x,int32_t y){return bounds.cursor.pixels[y*CursorFrameCapacity+x];};
        // Left of and above the tip only the ring is drawn: white core, dark edge.
        CHECK(hx==51 && hy==51);
        CHECK(at(hx-46,hy)==0xffffffff && at(hx-51,hy)==0xff000000);
        CHECK(at(hx,hy-46)==0xffffffff && at(hx,hy-51)==0xff000000);
    }
    static CursorFrame copy; copy=bounds.cursor;
    CHECK(CursorFramesEqual(copy,bounds.cursor));
    ComposeCursorFrame(busy128,CursorLocator::PulseMs,128,bounds.cursor);
    CHECK(bounds.cursor.width<=CursorFrameCapacity && bounds.cursor.height<=CursorFrameCapacity);
    CHECK(!CursorFramesEqual(copy,bounds.cursor));
    copy=bounds.cursor; copy.pixels[(copy.height-1)*CursorFrameCapacity+copy.width-1]^=1;
    CHECK(!CursorFramesEqual(copy,bounds.cursor));
    copy=bounds.cursor; copy.hotX^=1;
    CHECK(!CursorFramesEqual(copy,bounds.cursor));
    CHECK(bounds.before==0x12345678 && bounds.after==0x87654321);
    // Back to the plain image: its size and hotspot, and nothing left of the ring.
    ComposeCursorFrame(busy128,0,128,bounds.cursor);
    CHECK(bounds.cursor.width==128 && bounds.cursor.height==128);
    CHECK(bounds.cursor.hotX==busy128.hotX && bounds.cursor.hotY==busy128.hotY);
    for (uint32_t y=0; y<CursorFrameCapacity; ++y)
        for (uint32_t x=0; x<CursorFrameCapacity; ++x)
            CHECK(bounds.cursor.pixels[y*CursorFrameCapacity+x]==(x<128 && y<128 ? busy128.pixels[y*CursorCapacity+x] : 0u));
    CHECK(bounds.before==0x12345678 && bounds.after==0x87654321);
    // A plain 64 px frame still fits the 64 px hardware planes, pixel for pixel.
    {
        static CursorImage arrow64;
        static CursorFrame frame64;
        FillCursorArtwork(CursorShape::Arrow,64,arrow64);
        ComposeCursorFrame(arrow64,0,64,frame64);
        CHECK(PackHardwareCursor(frame64,packed) && packed.width==arrow64.width && packed.height==arrow64.height);
        CHECK(packed.hotX==arrow64.hotX && packed.hotY==arrow64.hotY);
        for (uint32_t y=0; y<packed.height; ++y)
            for (uint32_t x=0; x<packed.width; ++x)
                CHECK(packed.pixels[y*HardwareCursorCapacity+x]==arrow64.pixels[y*CursorCapacity+x]);
    }

    // The locator ring is never clipped and keeps its full size at every
    // cursor size, plain or busy, in every pulse phase: the image is kept
    // pixel for pixel (shifted by the hotspot's move), the ring reaches the
    // same distance left of and above the hotspot, a whole circle near its
    // outer edge lies inside the frame, and the frame fits its canvas with
    // nothing written outside width x height.
    int32_t widest[2]={0,0};
    for (uint32_t side : {24u, 32u, 48u, 64u, 96u, 128u})
        for (const bool busyBadge : {false, true}) {
            static CursorImage image;
            static CursorFrame ring;
            FillCursorArtwork(CursorShape::Arrow, side, image);
            if (busyBadge) PaintCursorBusy(image, side, 700, 0xff00ddaa);
            ring = CursorFrame{};
            int32_t previous = 0, pulseWidest = 0;
            for (uint32_t phase = 1; phase <= CursorLocator::DurationMs; ++phase) {
                ComposeCursorFrame(image, phase, side, ring);
                CHECK(ring.width <= CursorFrameCapacity && ring.height <= CursorFrameCapacity);
                const int32_t shiftX = ring.hotX - image.hotX, shiftY = ring.hotY - image.hotY;
                CHECK(shiftX >= 0 && shiftY >= 0);
                CHECK(uint32_t(shiftX) + image.width <= ring.width && uint32_t(shiftY) + image.height <= ring.height);
                for (uint32_t y = 0; y < image.height; ++y)
                    for (uint32_t x = 0; x < image.width; ++x)
                        if (image.pixels[y * CursorCapacity + x] >> 24)
                            CHECK(ring.pixels[(y + shiftY) * CursorFrameCapacity + x + shiftX] == image.pixels[y * CursorCapacity + x]);
                const auto opaque = [&](int32_t x, int32_t y) {
                    return x >= 0 && y >= 0 && uint32_t(x) < ring.width && uint32_t(y) < ring.height &&
                           (ring.pixels[y * CursorFrameCapacity + x] >> 24);
                };
                int32_t left = 0, up = 0;
                for (int32_t d = 1; d <= ring.hotX; ++d) if (opaque(ring.hotX - d, ring.hotY)) left = d;
                for (int32_t d = 1; d <= ring.hotY; ++d) if (opaque(ring.hotX, ring.hotY - d)) up = d;
                CHECK(left > 0 && left == up && left <= int32_t(CursorLocatorReach));
                CHECK(uint32_t(ring.hotX + left) < ring.width && uint32_t(ring.hotY + left) < ring.height);
                // Each pulse grows; the second starts again from the smallest ring.
                if (phase == CursorLocator::PulseMs + 1) previous = 0;
                CHECK(left >= previous); previous = left;
                if (left > pulseWidest) pulseWidest = left;
                for (uint32_t step = 0; step < 360; ++step) {
                    const double angle = step * 3.14159265358979323846 / 180.0;
                    const int32_t r = left - 3;
                    const int32_t x = ring.hotX + int32_t(__builtin_lround(r * __builtin_cos(angle)));
                    const int32_t y = ring.hotY + int32_t(__builtin_lround(r * __builtin_sin(angle)));
                    CHECK(opaque(x, y));
                }
                for (uint32_t y = 0; y < CursorFrameCapacity; ++y)
                    for (uint32_t x = y < ring.height ? ring.width : 0; x < CursorFrameCapacity; ++x)
                        CHECK(!ring.pixels[y * CursorFrameCapacity + x]);
            }
            // Full size: the widest ring is the same at every size, at the
            // canvas-independent reach.
            CHECK(pulseWidest >= int32_t(CursorLocatorReach) - 1);
            if (!widest[busyBadge]) widest[busyBadge] = pulseWidest;
            CHECK(pulseWidest == widest[busyBadge]);
        }

    // Ownership: a window's cursor shows only over that window, the arrow
    // elsewhere (desktop/chrome = 0, another window), back on return; a held
    // button keeps the current choice; unowned images never show.
    CursorOwnership own;
    CHECK(!own.Update(0,false));
    // Gen 460: Xwayland's root "X" cursor, set after wl_pointer.leave while
    // the pointer was over the taskbar (hover 0), came in with no owner and
    // showed over the taskbar, the desktop and the kernel Terminal (5).
    own.Set(0,0,false);CHECK(!own.showClient);
    CHECK(!own.Update(0,false) && !own.Update(5,false) && !own.Update(0,true));
    own.Set(0,5,false);CHECK(!own.showClient && !own.Update(5,false));
    own.Set(7,7,false);CHECK(own.showClient);
    CHECK(!own.Update(0,false));CHECK(!own.Update(9,false));CHECK(own.Update(7,false));
    CHECK(own.Update(0,true));CHECK(!own.Update(0,false));CHECK(!own.Update(7,true));CHECK(own.Update(7,false));
    own.Set(7,0,false);CHECK(!own.showClient);
    // Same owner re-setting during a drag outside its window keeps showing it.
    own.Set(7,7,false);CHECK(own.Update(0,true));own.Set(7,0,true);CHECK(own.showClient);
    own.Set(9,0,true);CHECK(!own.showClient);
    // Resize shapes: edges map to the four arrows; each bitmap is the right
    // size, opaque at its centre hotspot, symmetric, and scales with its hotspot.
    CHECK(CursorShapeForEdges(0)==CursorShape::Arrow);
    CHECK(CursorShapeForEdges(1)==CursorShape::ResizeH && CursorShapeForEdges(4)==CursorShape::ResizeH);
    CHECK(CursorShapeForEdges(2)==CursorShape::ResizeV && CursorShapeForEdges(8)==CursorShape::ResizeV);
    CHECK(CursorShapeForEdges(3)==CursorShape::ResizeNwse && CursorShapeForEdges(12)==CursorShape::ResizeNwse);
    CHECK(CursorShapeForEdges(6)==CursorShape::ResizeNesw && CursorShapeForEdges(9)==CursorShape::ResizeNesw);
    const uint32_t preferences[]={24,32,48,64};
    const uint32_t hiDpi[]={48,64,96,128};
    for (unsigned i=0; i<4; ++i) {
        CHECK(CursorArtworkPixels(preferences[i],100)==preferences[i]);
        CHECK(CursorArtworkVariant(preferences[i])==preferences[i]);
        CHECK(CursorArtworkPixels(preferences[i],200)==hiDpi[i]);
        CHECK(CursorArtworkVariant(hiDpi[i])==hiDpi[i]);
    }
    CHECK(CursorArtworkVariant(CursorArtworkPixels(24,120))==32);
    CHECK(CursorArtworkVariant(CursorArtworkPixels(32,135))==48);
    CHECK(CursorArtworkVariant(CursorArtworkPixels(48,150))==96);
    CHECK(CursorArtworkVariant(CursorArtworkPixels(64,175))==128);
    CHECK(CursorArtworkPixels(64,400)==128);
    for (const auto kind : {CursorShape::Arrow,CursorShape::ResizeH,CursorShape::ResizeV,
                            CursorShape::ResizeNwse,CursorShape::ResizeNesw,CursorShape::DockGrip}) {
        for (uint32_t size : {24u,32u,48u,64u,74u,96u,128u}) {
            FillCursorArtwork(kind,size,source);
            CHECK(source.width==size && source.height==size);
            if (kind!=CursorShape::Arrow) {
                CHECK(source.hotX==int(size/2) && source.hotY==int(size/2));
                const uint32_t center=source.pixels[source.hotY*CursorCapacity+source.hotX];
                CHECK((center>>24)==255 && (center&255)>=128);
            }
            CHECK(!source.pixels[0] && CursorPixelsHaveAlpha(source.pixels,size,size));
            bool antialiased=false;
            for (uint32_t y=0; y<size; ++y)
                for (uint32_t x=0; x<size; ++x) {
                    const uint32_t alpha=source.pixels[y*CursorCapacity+x]>>24;
                    antialiased|=alpha>0 && alpha<255;
                }
            CHECK(antialiased);
        }
    }
    FillCursorArtwork(CursorShape::ResizeH,24,source);
    FillCursorArtwork(CursorShape::ResizeV,24,first);
    CHECK(source.pixels[12*CursorCapacity+2] && !source.pixels[2*CursorCapacity+12]);
    CHECK(first.pixels[2*CursorCapacity+12] && !first.pixels[12*CursorCapacity+2]);
    // Drag cursors: feedback bits to shapes, then the artwork itself.
    CHECK(CursorShapeForDrag(0)==CursorShape::DragMove && CursorShapeForDrag(1)==CursorShape::DragFileMove);
    CHECK(CursorShapeForDrag(8)==CursorShape::DragNone && CursorShapeForDrag(9)==CursorShape::DragFileNone);
    CHECK(CursorShapeForDrag(8|2)==CursorShape::DragMove && CursorShapeForDrag(8|2|1)==CursorShape::DragFileMove);
    CHECK(CursorShapeForDrag(8|4)==CursorShape::DragCopy && CursorShapeForDrag(8|4|1)==CursorShape::DragFileCopy);
    CHECK(CursorShapeForDrag(8|4|2|1)==CursorShape::DragFileCopy);
    CHECK(!CursorShapeIsDrag(CursorShape::Crosshair) && CursorShapeIsDrag(CursorShape::DragNone));
    for (uint32_t size : {24u,32u,48u,64u,74u,96u,128u}) {
        static CursorImage hand, file, copy, none;
        FillCursorArtwork(CursorShape::DragMove,size,hand);
        FillCursorArtwork(CursorShape::DragFileMove,size,file);
        FillCursorArtwork(CursorShape::DragFileCopy,size,copy);
        FillCursorArtwork(CursorShape::DragFileNone,size,none);
        CHECK(hand.width==size && hand.hotX>0 && hand.hotX<int(size/3) && hand.hotY<int(size/3));
        CHECK(CursorPixelsHaveAlpha(hand.pixels,size,size) && !hand.pixels[0]);
        // The sheet adds white ink right of the hand; the hand alone has none there.
        const uint32_t sheet=(size*33/48)*CursorCapacity+size*16/24;
        CHECK(!(hand.pixels[sheet]>>24) && (file.pixels[sheet]>>24)==255 && (file.pixels[sheet]&255)>=192);
        // The badge centre: white glyph over a coloured disc; copy green, none red.
        const uint32_t centre=(size*37/48)*CursorCapacity+size*37/48;
        CHECK((copy.pixels[centre]>>24)==255 && (copy.pixels[centre]&0xffffffu)==0xffffffu);
        const uint32_t ring=(size*37/48)*CursorCapacity+size*37/48+size*3/24-1;
        CHECK(((copy.pixels[ring]>>8)&255)>((copy.pixels[ring]>>16)&255));
        CHECK(((none.pixels[ring]>>16)&255)>((none.pixels[ring]>>8)&255));
        const uint32_t above=(size*37/48-size/16)*CursorCapacity+size*37/48; // plus arm, not the bar
        CHECK((copy.pixels[above]&0xffffffu)==0xffffffu && (none.pixels[above]&0xffffffu)!=0xffffffu);
        CHECK(!(file.pixels[(size-1)*CursorCapacity+size-1]>>24) && (copy.pixels[centre]>>24));
    }
    std::puts("cursor composition: native sizes, artwork, animation, hotspot, bounds, locator ring and ownership PASS");
}
