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
    static struct Guarded {uint64_t before=0x12345678;CursorImage cursor;uint64_t after=0x87654321;} bounds;
    FillCursorArtwork(CursorShape::Arrow,128,bounds.cursor);
    PaintCursorBusy(bounds.cursor,128,700,0xff00ddaa);
    CHECK(!PackHardwareCursor(bounds.cursor,packed));
    AddCursorLocator(bounds.cursor,1,128);
    CHECK(bounds.cursor.width==128 && bounds.cursor.height==128);
    CHECK(bounds.cursor.pixels[bounds.cursor.hotY*CursorCapacity+bounds.cursor.hotX+46]==0xffffffff);
    CHECK(bounds.cursor.pixels[bounds.cursor.hotY*CursorCapacity+bounds.cursor.hotX+51]==0xff000000);
    CHECK(bounds.before==0x12345678 && bounds.after==0x87654321);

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
    std::puts("cursor composition: native sizes, artwork, animation, hotspot, bounds and ownership PASS");
}
