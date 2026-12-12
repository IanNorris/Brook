#include "cursor_artwork.h"

namespace brook {
namespace {
struct CursorArtwork {
    uint32_t side;
    // 0-5 CursorShape outlines, 6 busy spinner (side/3), 7 grabbing hand,
    // 8 hand holding a sheet, 9 badge disc, 10 plus glyph, 11 bar glyph.
    const uint8_t* shapes[12];
};
#include "cursor_artwork_data.inc"
static_assert(artwork[sizeof(artwork)/sizeof(artwork[0])-1].side == CursorCapacity);

const CursorArtwork& FindArtwork(uint32_t pixels)
{
    for (const auto& variant : artwork)
        if (variant.side >= pixels) return variant;
    return artwork[sizeof(artwork)/sizeof(artwork[0])-1];
}

// Average covered source pixels in premultiplied space. Each source sample
// encodes total coverage in its high nibble and white coverage in its low.
uint32_t ArtPixel(const uint8_t* samples, uint32_t source, uint32_t dest,
                  uint32_t x, uint32_t y)
{
    uint32_t alpha=0, white=0;
    const uint32_t left=x*source, right=left+source, top=y*source, bottom=top+source;
    for (uint32_t sy=top/dest; sy*dest<bottom; ++sy) {
        const uint32_t y0=sy*dest>top?sy*dest:top;
        const uint32_t y1=(sy+1)*dest<bottom?(sy+1)*dest:bottom;
        for (uint32_t sx=left/dest; sx*dest<right; ++sx) {
            const uint32_t x0=sx*dest>left?sx*dest:left;
            const uint32_t x1=(sx+1)*dest<right?(sx+1)*dest:right;
            const uint32_t weight=(x1-x0)*(y1-y0);
            const uint8_t ink=samples[sy*source+sx];
            alpha+=(ink>>4)*weight;
            white+=(ink&15)*weight;
        }
    }
    if (!alpha) return 0;
    const uint32_t area=source*source;
    const uint32_t gray=(white*255+alpha/2)/alpha;
    return (((alpha*17+area/2)/area)<<24) | gray*0x010101u;
}
}

uint32_t CursorArtworkVariant(uint32_t pixels) { return FindArtwork(pixels).side; }

namespace {
constexpr uint32_t DragBadgeRim = 0x101318u, DragCopyFill = 0x2ea44fu, DragNoneFill = 0xd73a49u;

uint32_t Mix(uint32_t from, uint32_t to, uint32_t amount) // amount 0-255, RGB only
{
    uint32_t out = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const uint32_t a = (from >> shift) & 255, b = (to >> shift) & 255;
        out |= ((a * (255 - amount) + b * amount + 127) / 255) << shift;
    }
    return out;
}

// The hand (with its sheet for files), then a copy or no-drop badge over
// its lower right: a coloured disc with a dark rim and a white glyph.
void FillDragArtwork(const CursorArtwork& variant, CursorShape shape, uint32_t pixels, CursorImage& image)
{
    const bool file = shape >= CursorShape::DragFileMove;
    const bool copy = shape == CursorShape::DragCopy || shape == CursorShape::DragFileCopy;
    const bool none = shape == CursorShape::DragNone || shape == CursorShape::DragFileNone;
    const uint8_t* hand = variant.shapes[file ? 8 : 7];
    image.hotX = (pixels * 5 + 12) / 24;
    image.hotY = (pixels * 4 + 12) / 24;
    for (uint32_t y = 0; y < pixels; ++y)
        for (uint32_t x = 0; x < pixels; ++x) {
            uint32_t base = ArtPixel(hand, variant.side, pixels, x, y);
            if (copy || none) {
                const uint32_t disc = ArtPixel(variant.shapes[9], variant.side, pixels, x, y);
                const uint32_t discAlpha = disc >> 24;
                if (discAlpha) {
                    const uint32_t mark = ArtPixel(variant.shapes[copy ? 10 : 11], variant.side, pixels, x, y) >> 24;
                    uint32_t color = Mix(DragBadgeRim, copy ? DragCopyFill : DragNoneFill, disc & 255);
                    color = Mix(color, 0xffffffu, mark);
                    // Badge over hand, straight alpha.
                    const uint32_t baseAlpha = base >> 24;
                    const uint32_t outAlpha = discAlpha + baseAlpha * (255 - discAlpha) / 255;
                    uint32_t rgb = 0;
                    for (unsigned shift = 0; shift < 24; shift += 8) {
                        const uint32_t top = (color >> shift) & 255, under = (base >> shift) & 255;
                        const uint32_t premul = top * discAlpha + under * baseAlpha * (255 - discAlpha) / 255;
                        rgb |= ((premul + outAlpha / 2) / outAlpha) << shift;
                    }
                    base = outAlpha << 24 | rgb;
                }
            }
            image.pixels[y * CursorCapacity + x] = base;
        }
}
}

void FillCursorArtwork(CursorShape shape, uint32_t pixels, CursorImage& image)
{
    const auto& variant=FindArtwork(pixels);
    if (pixels>variant.side) pixels=variant.side;
    image={};
    image.width=image.height=pixels;
    if (CursorShapeIsDrag(shape)) {
        FillDragArtwork(variant,shape,pixels,image);
        return;
    }
    if (shape==CursorShape::Arrow) {
        image.hotX=(2*pixels+12)/24;
        image.hotY=(pixels+12)/24;
    } else {
        image.hotX=image.hotY=pixels/2;
    }
    if (shape==CursorShape::Crosshair) {
        // Drawn, not baked: thin white arms with a dark rim and an open centre
        // (the screenshot overlay's region cursor).
        const int c=int(pixels)/2, t=pixels>=40?2:1, arm=int(pixels)/2-1, gap=pixels>=40?3:2;
        auto on=[&](int x,int y){
            const int dx=x-c,dy=y-c;
            const bool v=dx>=-(t/2) && dx<t-t/2 && dy>=-arm && dy<=arm && (dy<-gap || dy>gap);
            const bool h=dy>=-(t/2) && dy<t-t/2 && dx>=-arm && dx<=arm && (dx<-gap || dx>gap);
            return v||h;
        };
        for (int y=0; y<int(pixels); ++y)
            for (int x=0; x<int(pixels); ++x) {
                uint32_t p=0;
                if (on(x,y)) p=0xffffffffu;
                else if (on(x-1,y)||on(x+1,y)||on(x,y-1)||on(x,y+1)) p=0xc0101318u;
                image.pixels[y*CursorCapacity+x]=p;
            }
        return;
    }
    const uint8_t* samples=variant.shapes[static_cast<unsigned>(shape)];
    for (uint32_t y=0; y<pixels; ++y)
        for (uint32_t x=0; x<pixels; ++x)
            image.pixels[y*CursorCapacity+x]=ArtPixel(samples,variant.side,pixels,x,y);
}

void PaintCursorBusy(CursorImage& image, uint32_t pixels, uint64_t nowMs, uint32_t accent)
{
    const auto& variant=FindArtwork(pixels);
    const uint32_t source=variant.side/3;
    const uint32_t badge=pixels<variant.side && pixels>=24?pixels/3:source;
    // Place the indicator opposite the hotspot. It only fills transparent
    // pixels and fits within the cursor frame, including on the hardware plane.
    if (image.width<badge || image.height<badge) return;
    const uint32_t left=image.width-badge, top=image.height-badge;
    const unsigned phase=(nowMs/100)%8;
    const uint8_t* samples=variant.shapes[6];
    for (uint32_t y=0; y<badge; ++y)
        for (uint32_t x=0; x<badge; ++x) {
            const uint8_t ink=samples[(y*source/badge)*source+x*source/badge];
            uint32_t& target=image.pixels[(top+y)*CursorCapacity+left+x];
            if ((ink>>4) && !(target>>24)) {
                const uint32_t color=(ink&15)==phase?accent:BROOK_CURSOR_BUSY_IDLE;
                target=(uint32_t(ink>>4)*17<<24) | (color&0xffffffu);
            }
        }
}
}
